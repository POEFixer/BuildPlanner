#pragma once
// One HTTPS GET or POST with WinHTTP, for build links (PobImport.h; a Mobalytics link POSTs its query,
// Mobalytics.h) and "Update tree data" (TreeData.h). No SDK. Sends a generic User-Agent
// ("POEFixer-BuildPlanner/1.0") and nothing about the user: no cookies, no Windows logon. The only header the
// caller adds is a POST's Content-Type; WinHTTP adds Host, Connection, a POST's Content-Length, and
// Accept-Encoding gzip / deflate because the plugin turns its decompression on.
//
// Threads: HttpSend blocks; call it on the job thread only, never on the render or watcher thread. It has no
// shared state, and when it returns no WinHTTP thread runs code of this module any more (bounded waits; the
// plugin's DLL may be unloaded right after the job thread is joined).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace bp {

struct HttpResult {
    int status = 0;            // HTTP status, 0 = no answer
    std::string body;          // at most maxBytes; "" unless Ok()
    std::string error;         // English, "" on success (status 200)
    bool Ok() const { return status == 200 && error.empty(); }
};

inline constexpr size_t kMaxRequestBodyBytes = 64u << 10;   // a POST's body
inline constexpr size_t kMaxContentTypeChars = 128;

// One request. Its rules are checked before the network is touched: a refused request sends nothing.
struct HttpRequest {
    std::string method = "GET";   // "GET" or "POST", exactly (anything else is refused)
    std::string url;
    std::string body;             // POST only (a GET with a body is refused); at most kMaxRequestBodyBytes
    std::string contentType;      // POST only, and required there: the value of its Content-Type header
                                  // ("application/json"); printable ASCII, at most kMaxContentTypeChars
};

// https:// on port 443 only (anything else is refused before the network is touched). A GET follows at
// most 5 redirects, each checked against the same rules again; a POST follows none (a redirect answers
// with its status and an error). Refuses a body larger than maxBytes (reading stops there) and one that
// ended before its Content-Length (status 200 with an error: a dropped connection). timeoutMs
// bounds each wait for the response and for body data; resolving the name, connecting and sending wait
// at most min(timeoutMs, 15 s) each. Only status 200 is Ok.
// `cancel` (may be null) is polled every 50 ms while any network step is outstanding: once it is set
// the request is aborted and the error is exactly "cancelled", normally within ~50 ms; no other cause has
// that text. A flag that is already set means no request at all.
// `allowedHosts`: when not empty, the host of the URL AND of every redirect must equal one of them
// (ASCII case-insensitive, exact: no subdomain matching); otherwise the error names the host
// ("the host ... is not allowed") and nothing is sent to it.
HttpResult HttpSend(const HttpRequest& request, size_t maxBytes, uint32_t timeoutMs, const std::atomic<bool>* cancel,
                    std::span<const std::string_view> allowedHosts = {});

// The decisions HttpSend makes on an answer, as pure functions (tests/TestHttp.cpp pins them).

// What follows an answer's status line: read the body (200 only), follow a redirect (301 / 302 / 303 /
// 307 / 308 of a GET, at most 5 hops: `hop` is the number already followed), or fail with `error`: a POST
// is never sent again elsewhere, any other status is "HTTP status N".
enum class HttpNext : uint8_t { ReadBody, FollowRedirect, Fail };
struct HttpStep {
    HttpNext next = HttpNext::Fail;
    std::string error;   // English, Fail only
};
HttpStep HttpStepForStatus(int status, bool post, int hop);

// A redirect's target, already resolved against the current URL (HttpResolveLocation): "" when it may be
// followed, else why not ("a redirect was refused: ..."): the URL rules of HttpSend (https on port 443,
// no user name or password) and `allowedHosts` (when not empty) apply to every hop.
std::string HttpRedirectRefused(const std::string& url, std::span<const std::string_view> allowedHosts);

// A Location header against the URL it answered (RFC 3986 reference forms, without dot segment
// removal: the server sees the path as given). "" when either is no valid text.
std::string HttpResolveLocation(const std::string& baseUrl, const std::string& location);

// Do `more` bytes still fit an answer that holds `have` bytes, under `maxBytes`? (Reading stops at
// the first chunk that does not: "response too large".)
bool HttpBodyFits(size_t have, size_t more, size_t maxBytes);

// Is an answer of `got` body bytes whole? `haveLength`: its headers gave a Content-Length (`length`).
bool HttpBodyComplete(size_t got, bool haveLength, size_t length);

// The download seam of the import and of the tree update: production passes a lambda over HttpSend
// bound to its allow-list, tests pass a fake that answers from memory (by method, URL and body).
using HttpFn = std::function<HttpResult(const HttpRequest& request, size_t maxBytes, uint32_t timeoutMs,
                                        const std::atomic<bool>* cancel)>;

} // namespace bp
