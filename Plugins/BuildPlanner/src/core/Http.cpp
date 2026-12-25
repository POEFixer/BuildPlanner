// See Http.h. WinHTTP in asynchronous mode, one request per call; RAII closes every handle. A GET's redirects
// are followed by hand (WinHTTP's own redirect policy is NEVER), so each hop meets the https:443 rule and the
// allow-list again.
//
// Why asynchronous: a synchronous WinHTTP call blocks for up to a whole timeout, and nothing reliable ends it
// early. Measured 2026-11-13 with a call blocked in the TLS handshake: closing the SESSION or the CONNECT
// handle from another thread does not abort it; closing the REQUEST handle does, but from another thread that
// is a race (the handle can be closed between a check and the next call made with it). So each operation is
// started, HttpSend's thread waits for its completion while polling `cancel` every kCancelPollMs, and on
// cancel that same thread closes the request handle, which is how WinHTTP documents cancelling an
// asynchronous request: one thread calls WinHTTP with each handle, closes it once and never uses it again.
//
// Memory and unload: the status callback (on WinHTTP's threads) only stores a completion in a refcounted
// Completion and signals. Whatever WinHTTP may still read or write after a cancel (ReadData's buffer, a
// POST's header and body) lives in the Completion too. Closing the request waits (bounded) for its
// HANDLE_CLOSING callback; that callback still has a few instructions to run then, so HttpSend last waits for
// the session's end (SessionEnd): when it returns, no WinHTTP thread is inside this module and the plugin's
// DLL may be unloaded.
#include "Http.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <climits>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>

#pragma comment(lib, "winhttp.lib")

namespace bp {
namespace {

constexpr wchar_t kUserAgent[] = L"POEFixer-BuildPlanner/1.0";
constexpr int kMaxRedirects = 5;
constexpr size_t kMaxUrlChars = 8192;
constexpr DWORD kMaxLocationBytes = 32 * 1024;
constexpr DWORD kReadChunk = 256 * 1024;
constexpr uint32_t kMaxSetupTimeoutMs = 15000;   // resolve / connect / send; receive keeps the caller's timeout
constexpr DWORD kCancelPollMs = 50;
constexpr DWORD kCloseWaitMs = 5000;   // for HANDLE_CLOSING after closing a request, and for the session's end
                                       // after that (normally immediate, under a millisecond after a cancel)

class Handle {
public:
    explicit Handle(HINTERNET h = nullptr) : h_(h) {}
    ~Handle() {
        if (h_) WinHttpCloseHandle(h_);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HINTERNET get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }

private:
    HINTERNET h_;
};

// Waits, once the session handle is closed, until WinHTTP has returned from the session's last callback:
// it sets the event of WINHTTP_OPTION_UNLOAD_NOTIFY_EVENT from its own code after that. Declare it BEFORE the
// session's Handle, so that it is destroyed after it.
class SessionEnd {
public:
    SessionEnd() = default;
    ~SessionEnd() {
        if (!event_) return;
        // On a timeout the handle is left open: WinHTTP may still set the event.
        if (!armed_ || WaitForSingleObject(event_, kCloseWaitMs) == WAIT_OBJECT_0) CloseHandle(event_);
    }
    SessionEnd(const SessionEnd&) = delete;
    SessionEnd& operator=(const SessionEnd&) = delete;

    // Without the option (refused, or no event) there is no wait.
    void Watch(HINTERNET session) {
        event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        armed_ = event_ && WinHttpSetOption(session, WINHTTP_OPTION_UNLOAD_NOTIFY_EVENT, &event_, sizeof(event_)) != FALSE;
    }

private:
    HANDLE event_ = nullptr;
    bool armed_ = false;
};

bool Cancelled(const std::atomic<bool>* cancel) { return cancel && cancel->load(std::memory_order_relaxed); }

// The completion state of one asynchronous request. Two references: HttpSend's (AsyncRequest) and the
// callback side's, which the HANDLE_CLOSING callback releases (WinHTTP's last callback for a handle).
// The callback writes `what` / `error` / `bytes` before SetEvent(done) and HttpSend reads them after
// waiting on it; one operation is outstanding at a time.
struct Completion {
    std::atomic<long> refs{2};
    HANDLE done = nullptr;     // auto-reset: the outstanding operation completed or failed
    HANDLE closed = nullptr;   // manual-reset: HANDLE_CLOSING arrived
    DWORD what = 0;            // the WINHTTP_CALLBACK_STATUS_* that completed it
    DWORD error = 0;           // REQUEST_ERROR's error
    DWORD bytes = 0;           // DATA_AVAILABLE's count, READ_COMPLETE's length
    std::unique_ptr<unsigned char[]> buf;   // WinHttpReadData's target: lives as long as WinHTTP may write it
    std::string sendBody;      // a POST's body: WinHttpSendRequest's optional data, kept as long as WinHTTP may read it
    std::wstring sendHeaders;  // a POST's "Content-Type: ...\r\n", likewise

    ~Completion() {
        if (done) CloseHandle(done);
        if (closed) CloseHandle(closed);
    }
    void Release() noexcept {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
};

void CALLBACK OnStatus(HINTERNET, DWORD_PTR context, DWORD status, LPVOID info, DWORD infoLength) {
    auto* c = reinterpret_cast<Completion*>(context);
    if (!c) return;
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        SetEvent(c->closed);
        c->Release();
        return;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        c->bytes = 0;
        break;
    case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
        c->bytes = (info && infoLength >= sizeof(DWORD)) ? *static_cast<const DWORD*>(info) : 0;
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        c->bytes = infoLength;
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
        const auto* result = static_cast<const WINHTTP_ASYNC_RESULT*>(info);
        c->error = (result && result->dwError != 0) ? result->dwError : static_cast<DWORD>(ERROR_WINHTTP_INTERNAL_ERROR);
        break;
    }
    default:
        return;   // nothing waits on the other notifications
    }
    c->what = status;
    SetEvent(c->done);
}

// One request handle in asynchronous mode. Only HttpSend's thread calls WinHTTP with it and closes it.
class AsyncRequest {
public:
    AsyncRequest() = default;
    ~AsyncRequest() { Close(); }
    AsyncRequest(const AsyncRequest&) = delete;
    AsyncRequest& operator=(const AsyncRequest&) = delete;

    // Opens a request for `object` and registers the status callback. 0, or the error.
    DWORD Open(HINTERNET connect, const wchar_t* verb, const wchar_t* object) {
        h_ = WinHttpOpenRequest(connect, verb, object, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!h_) return LastError();
        c_ = new (std::nothrow) Completion;
        if (!c_) return ERROR_NOT_ENOUGH_MEMORY;
        c_->done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        c_->closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!c_->done || !c_->closed) return LastError();
        c_->buf.reset(new (std::nothrow) unsigned char[kReadChunk]);
        if (!c_->buf) return ERROR_NOT_ENOUGH_MEMORY;
        DWORD_PTR context = reinterpret_cast<DWORD_PTR>(c_);
        if (!WinHttpSetOption(h_, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) return LastError();
        if (WinHttpSetStatusCallback(h_, &OnStatus, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) ==
            WINHTTP_INVALID_STATUS_CALLBACK)
            return LastError();
        callback_ = true;
        return 0;
    }

    HINTERNET get() const { return h_; }
    unsigned char* buffer() const { return c_->buf.get(); }
    DWORD bytes() const { return c_->bytes; }

    // Starts sending: a GET without data; a POST with its Content-Type header and its body, both copied
    // into the Completion first. The start call's result (FALSE = it failed at once), as for Finish.
    BOOL Send(const std::wstring& headers, std::string_view body) {
        if (!c_) return FALSE;
        if (headers.empty() && body.empty())
            return WinHttpSendRequest(h_, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
        c_->sendHeaders = headers;
        c_->sendBody.assign(body.data(), body.size());
        const DWORD length = static_cast<DWORD>(c_->sendBody.size());   // <= kMaxRequestBodyBytes
        return WinHttpSendRequest(h_, c_->sendHeaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : c_->sendHeaders.c_str(),
                                  c_->sendHeaders.empty() ? 0 : static_cast<DWORD>(-1L),
                                  length ? c_->sendBody.data() : WINHTTP_NO_REQUEST_DATA, length, length, 0);
    }

    // Finishes an operation just started: `started` is the start call's result (FALSE = it failed at
    // once, GetLastError has why). Waits for the completion `expected`, polling `cancel`. 0, or the
    // error; on cancel the request is closed (aborting the operation) and the error is
    // ERROR_WINHTTP_OPERATION_CANCELLED.
    DWORD Finish(BOOL started, DWORD expected, const std::atomic<bool>* cancel) {
        if (!started) return LastError();
        if (!c_) return ERROR_WINHTTP_INTERNAL_ERROR;   // closed already: nothing to wait for
        for (;;) {
            const DWORD w = WaitForSingleObject(c_->done, cancel ? kCancelPollMs : INFINITE);
            if (w == WAIT_OBJECT_0) break;
            if (w != WAIT_TIMEOUT) {
                Close();
                return ERROR_WINHTTP_INTERNAL_ERROR;
            }
            if (Cancelled(cancel)) {
                Close();
                return ERROR_WINHTTP_OPERATION_CANCELLED;
            }
        }
        if (c_->what == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) return c_->error;
        return c_->what == expected ? 0 : static_cast<DWORD>(ERROR_WINHTTP_INTERNAL_ERROR);
    }

    // Closes the handle (aborting an outstanding operation) and waits, bounded, for its HANDLE_CLOSING
    // callback. Idempotent. The Completion stays alive until the callback side lets go of it, so a late
    // callback never touches freed memory.
    void Close() noexcept {
        if (h_) {
            const bool closedOk = WinHttpCloseHandle(h_) != FALSE;
            h_ = nullptr;
            if (callback_ && closedOk) WaitForSingleObject(c_->closed, kCloseWaitMs);
        }
        if (c_) {
            if (!callback_) c_->Release();   // no callback will ever release the callback side's reference
            c_->Release();
            c_ = nullptr;
        }
    }

private:
    static DWORD LastError() {
        const DWORD e = GetLastError();
        return e != 0 ? e : static_cast<DWORD>(ERROR_WINHTTP_INTERNAL_ERROR);
    }

    HINTERNET h_ = nullptr;
    Completion* c_ = nullptr;
    bool callback_ = false;
};

wchar_t LowerW(wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c; }

bool StartsWithIW(std::wstring_view s, std::wstring_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i)
        if (LowerW(s[i]) != LowerW(prefix[i])) return false;
    return true;
}

std::wstring Widen(const std::string& s) {
    if (s.empty() || s.size() > static_cast<size_t>(INT_MAX)) return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n) != n) return {};
    return w;
}

bool HasControlOrSpace(std::wstring_view s) {
    for (wchar_t c : s)
        if (c <= 0x20 || c == 0x7F) return true;
    return false;
}

std::wstring StripFragment(std::wstring s) {
    const size_t hash = s.find(L'#');
    if (hash != std::wstring::npos) s.resize(hash);
    return s;
}

std::string ErrorText(const char* what, DWORD code) {
    switch (code) {
    case ERROR_WINHTTP_TIMEOUT: return std::string(what) + ": the server did not answer in time";
    case ERROR_WINHTTP_NAME_NOT_RESOLVED: return "the server name could not be resolved (no internet connection?)";
    case ERROR_WINHTTP_CANNOT_CONNECT: return "could not connect to the server";
    case ERROR_WINHTTP_CONNECTION_ERROR: return "the connection was reset";
    case ERROR_WINHTTP_SECURE_FAILURE: return "the secure connection failed (certificate or TLS error)";
    case ERROR_WINHTTP_INVALID_URL:
    case ERROR_WINHTTP_UNRECOGNIZED_SCHEME: return "the URL is not valid";
    case ERROR_WINHTTP_OPERATION_CANCELLED: return std::string(what) + ": the request was aborted";   // not by our flag
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE: return "the server sent an invalid response";
    default: return std::string(what) + " failed (WinHTTP error " + std::to_string(code) + ")";
    }
}

struct Target {
    std::wstring host;
    std::wstring object;   // path + query, "/" at least
};

// Accepts https://host[:443]/path?query only (no other scheme or port, no user info).
bool CrackHttps(const std::wstring& url, Target& out, std::string& error) {
    if (url.empty() || url.size() > kMaxUrlChars) {
        error = "the URL is empty or too long";
        return false;
    }
    if (HasControlOrSpace(url)) {
        error = "the URL contains spaces or control characters";
        return false;
    }
    if (!StartsWithIW(url, L"https://")) {
        error = "only https:// URLs are allowed";
        return false;
    }
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUserNameLength = static_cast<DWORD>(-1);
    uc.dwPasswordLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        error = "the URL is not valid";
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS) {
        error = "only https:// URLs are allowed";
        return false;
    }
    if (uc.nPort != INTERNET_DEFAULT_HTTPS_PORT) {
        error = "only the standard https port (443) is allowed";
        return false;
    }
    if (!uc.lpszHostName || uc.dwHostNameLength == 0) {
        error = "the URL has no host";
        return false;
    }
    if (uc.dwUserNameLength > 0 || uc.dwPasswordLength > 0) {
        error = "URLs with a user name or password are not allowed";
        return false;
    }
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.object.clear();
    if (uc.lpszUrlPath && uc.dwUrlPathLength > 0) out.object.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (out.object.empty() || out.object[0] != L'/') out.object.insert(out.object.begin(), L'/');
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0) out.object.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    return true;
}

// The Location header of a 3xx, or "" when there is none (or it is unreasonably long).
std::wstring QueryLocation(HINTERNET request) {
    DWORD bytes = 0;
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &bytes,
                            WINHTTP_NO_HEADER_INDEX) ||
        GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0 || bytes > kMaxLocationBytes)
        return {};
    std::wstring buf(bytes / sizeof(wchar_t) + 1, L'\0');
    DWORD size = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, buf.data(), &size, WINHTTP_NO_HEADER_INDEX))
        return {};
    buf.resize(std::min<size_t>(buf.size(), size / sizeof(wchar_t)));
    while (!buf.empty() && (buf.back() == L' ' || buf.back() == L'\t' || buf.back() == L'\0')) buf.pop_back();
    size_t lead = 0;
    while (lead < buf.size() && (buf[lead] == L' ' || buf[lead] == L'\t')) ++lead;
    return buf.substr(lead);
}

// HttpResolveLocation (Http.h) on wide text.
std::wstring Resolve(const Target& base, std::wstring loc) {
    loc = StripFragment(std::move(loc));
    if (StartsWithIW(loc, L"https://") || StartsWithIW(loc, L"http://")) return loc;   // http is refused by CrackHttps
    if (loc.size() >= 2 && loc[0] == L'/' && loc[1] == L'/') return L"https:" + loc;
    const std::wstring origin = L"https://" + base.host;
    if (!loc.empty() && loc[0] == L'/') return origin + loc;
    std::wstring path = base.object;
    if (const size_t q = path.find(L'?'); q != std::wstring::npos) path.resize(q);
    if (loc.empty()) return origin + base.object;
    if (loc[0] == L'?') return origin + path + loc;
    const size_t slash = path.rfind(L'/');
    return origin + (slash == std::wstring::npos ? std::wstring(L"/") : path.substr(0, slash + 1)) + loc;
}

void SetDwordOption(HINTERNET h, DWORD option, DWORD value) {
    WinHttpSetOption(h, option, &value, sizeof(value));   // best effort
}

// The allow-list: an empty list allows every host; otherwise an exact, ASCII case-insensitive match.
bool HostAllowed(const std::wstring& host, std::span<const std::string_view> allowed) {
    if (allowed.empty()) return true;
    for (const std::string_view a : allowed) {
        if (a.size() != host.size()) continue;
        bool same = true;
        for (size_t i = 0; i < a.size() && same; ++i)
            same = LowerW(host[i]) == LowerW(static_cast<wchar_t>(static_cast<unsigned char>(a[i])));
        if (same) return true;
    }
    return false;
}

std::string NarrowAscii(const std::wstring& s) {
    std::string out;
    out.reserve(s.size());
    for (const wchar_t c : s) out.push_back((c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '?');
    return out;
}

// The target of a redirect hop: "" (and `out` filled) when it may be followed, else why not.
std::string HopRefused(const std::wstring& url, Target& out, std::span<const std::string_view> allowedHosts) {
    std::string err;
    if (!CrackHttps(url, out, err)) return "a redirect was refused: " + err;
    if (!HostAllowed(out.host, allowedHosts)) return "a redirect was refused: the host " + NarrowAscii(out.host) + " is not allowed";
    return {};
}

std::string NarrowUtf8(const std::wstring& w) {
    if (w.empty() || w.size() > static_cast<size_t>(INT_MAX)) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr) != n) return {};
    return s;
}

// The request rules of Http.h before anything else: "" when the request may be sent, else why not.
std::string RequestRuleBroken(const HttpRequest& req) {
    if (req.method == "GET") {
        if (!req.body.empty() || !req.contentType.empty()) return "a GET request carries no body and no content type";
        return {};
    }
    if (req.method != "POST") return "the request method must be GET or POST";
    if (req.contentType.empty() || req.contentType.size() > kMaxContentTypeChars) return "a POST request needs a content type";
    for (const char c : req.contentType)
        if (c < 0x20 || c > 0x7E) return "the content type holds a character that is not printable ASCII";
    if (req.body.size() > kMaxRequestBodyBytes) return "the request body is larger than " + std::to_string(kMaxRequestBodyBytes) + " bytes";
    return {};
}

} // namespace

HttpStep HttpStepForStatus(int status, bool post, int hop) {
    HttpStep s;
    if (status == 200) {
        s.next = HttpNext::ReadBody;
        return s;
    }
    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        if (post) s.error = "the server redirected the POST request (HTTP status " + std::to_string(status) + "): not followed";
        else if (hop >= kMaxRedirects) s.error = "too many redirects";
        else s.next = HttpNext::FollowRedirect;
        return s;
    }
    s.error = "HTTP status " + std::to_string(status);
    return s;
}

std::string HttpRedirectRefused(const std::string& url, std::span<const std::string_view> allowedHosts) {
    try {
        if (url.size() > kMaxUrlChars) return "a redirect was refused: the URL is too long";
        const std::wstring w = StripFragment(Widen(url));
        if (w.empty()) return "a redirect was refused: the URL is empty or not valid UTF-8";
        Target target;
        return HopRefused(w, target, allowedHosts);
    } catch (...) {
        return "a redirect was refused: out of memory";
    }
}

std::string HttpResolveLocation(const std::string& baseUrl, const std::string& location) {
    try {
        Target base;
        std::string err;
        const std::wstring w = StripFragment(Widen(baseUrl));
        if (w.empty() || !CrackHttps(w, base, err)) return {};
        const std::wstring loc = Widen(location);
        if (loc.empty() && !location.empty()) return {};
        return NarrowUtf8(Resolve(base, loc));
    } catch (...) {
        return {};
    }
}

bool HttpBodyFits(size_t have, size_t more, size_t maxBytes) { return have <= maxBytes && more <= maxBytes - have; }

bool HttpBodyComplete(size_t got, bool haveLength, size_t length) { return !haveLength || got >= length; }

HttpResult HttpSend(const HttpRequest& req, size_t maxBytes, uint32_t timeoutMs, const std::atomic<bool>* cancel,
                    std::span<const std::string_view> allowedHosts) {
    const std::string& url = req.url;
    const bool post = req.method == "POST";
    HttpResult r;
    auto fail = [&r](std::string e) {
        r.body.clear();
        r.error = std::move(e);
        return r;
    };
    // A failed WinHTTP operation: "cancelled" only when the flag is set (Finish aborts for nothing else),
    // else its own text.
    auto failCall = [&](const char* what, DWORD code) {
        if (Cancelled(cancel)) return fail("cancelled");
        return fail(ErrorText(what, code));
    };
    try {
        if (const std::string broken = RequestRuleBroken(req); !broken.empty()) return fail(broken);
        if (url.size() > kMaxUrlChars) return fail("the URL is too long");
        std::wstring current = Widen(url);
        if (current.empty()) return fail(url.empty() ? "the URL is empty" : "the URL is not valid UTF-8");
        current = StripFragment(std::move(current));
        Target target;
        std::string err;
        if (!CrackHttps(current, target, err)) return fail(err);
        if (!HostAllowed(target.host, allowedHosts)) return fail("the host " + NarrowAscii(target.host) + " is not allowed");
        if (Cancelled(cancel)) return fail("cancelled");

        SessionEnd ended;   // declared before `session`: waits after the session handle is closed
        HINTERNET hs = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                                   WINHTTP_FLAG_ASYNC);
        if (!hs)
            hs = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
        const Handle session(hs);
        if (!session) return fail(ErrorText("opening WinHTTP", GetLastError()));
        ended.Watch(session.get());
        const int setupMs = static_cast<int>(std::clamp<uint32_t>(timeoutMs, 1u, kMaxSetupTimeoutMs));
        const int receiveMs = static_cast<int>(std::clamp<uint32_t>(timeoutMs, 1u, static_cast<uint32_t>(INT_MAX)));
        if (!WinHttpSetTimeouts(session.get(), setupMs, setupMs, setupMs, receiveMs))
            return fail(ErrorText("setting the timeouts", GetLastError()));
        SetDwordOption(session.get(), WINHTTP_OPTION_REDIRECT_POLICY, WINHTTP_OPTION_REDIRECT_POLICY_NEVER);
        // A POST names its content type in the one header it adds (checked printable ASCII above).
        const std::wstring headers = post ? L"Content-Type: " + std::wstring(req.contentType.begin(), req.contentType.end()) + L"\r\n"
                                          : std::wstring();
        const wchar_t* const verb = post ? L"POST" : L"GET";

        for (int hop = 0;; ++hop) {
            if (hop > 0) {
                if (std::string why = HopRefused(current, target, allowedHosts); !why.empty()) return fail(std::move(why));
            }
            if (Cancelled(cancel)) return fail("cancelled");
            const Handle connect(WinHttpConnect(session.get(), target.host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
            if (!connect) return fail(ErrorText("connecting", GetLastError()));
            AsyncRequest request;   // declared after `connect`: closed (and its callback done) before it
            if (const DWORD e = request.Open(connect.get(), verb, target.object.c_str()); e != 0) return fail(ErrorText("opening the request", e));
            SetDwordOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS);
            SetDwordOption(request.get(), WINHTTP_OPTION_AUTOLOGON_POLICY, WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH);
#ifdef WINHTTP_OPTION_DECOMPRESSION
            SetDwordOption(request.get(), WINHTTP_OPTION_DECOMPRESSION, WINHTTP_DECOMPRESSION_FLAG_ALL);   // Windows 8.1+; ignored if refused
#endif
            DWORD e = request.Finish(request.Send(headers, post ? std::string_view(req.body) : std::string_view()),
                                     WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, cancel);
            if (e != 0) return failCall("sending the request", e);
            e = request.Finish(WinHttpReceiveResponse(request.get(), nullptr), WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, cancel);
            if (e != 0) return failCall("receiving the response", e);
            DWORD status = 0, len = sizeof(status);
            if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                     &status, &len, WINHTTP_NO_HEADER_INDEX))
                return failCall("reading the status", GetLastError());
            r.status = static_cast<int>(std::min<DWORD>(status, 999));
            const HttpStep step = HttpStepForStatus(r.status, post, hop);
            if (step.next == HttpNext::Fail) return fail(step.error);
            if (step.next == HttpNext::FollowRedirect) {
                const std::wstring loc = QueryLocation(request.get());
                if (loc.empty()) return fail("a redirect without a Location header");
                current = Resolve(target, loc);   // checked at the top of the next hop (HopRefused)
                continue;
            }

            DWORD contentLength = 0;
            len = sizeof(contentLength);
            // Fails for a chunked answer and for a compressed one: WinHTTP drops the header it no longer fits.
            const bool haveLength = WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                                        WINHTTP_HEADER_NAME_BY_INDEX, &contentLength, &len, WINHTTP_NO_HEADER_INDEX) != FALSE;
            if (haveLength) r.body.reserve(std::min<size_t>(contentLength, maxBytes));   // a hint only: the cap below is what counts
            for (;;) {
                if (Cancelled(cancel)) return fail("cancelled");
                e = request.Finish(WinHttpQueryDataAvailable(request.get(), nullptr), WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, cancel);
                if (e != 0) return failCall("reading the response", e);
                const DWORD avail = request.bytes();
                if (avail == 0) break;
                if (!HttpBodyFits(r.body.size(), avail, maxBytes)) return fail("response too large");
                const DWORD want = std::min(avail, kReadChunk);
                e = request.Finish(WinHttpReadData(request.get(), request.buffer(), want, nullptr), WINHTTP_CALLBACK_STATUS_READ_COMPLETE,
                                   cancel);
                if (e != 0) return failCall("reading the response", e);
                const DWORD got = std::min(request.bytes(), want);
                if (got == 0) break;
                r.body.append(reinterpret_cast<const char*>(request.buffer()), got);
            }
            // WinHTTP reports a connection that closed early as an ordinary end of the data.
            if (!HttpBodyComplete(r.body.size(), haveLength, contentLength)) return fail("the connection ended before the whole answer arrived");
            r.error.clear();
            return r;
        }
    } catch (const std::bad_alloc&) {
        return fail("out of memory");
    } catch (...) {
        return fail("the download failed");
    }
}

} // namespace bp
