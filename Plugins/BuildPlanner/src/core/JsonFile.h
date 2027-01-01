#pragma once
// File I/O for the plugin's JSON files: a size-capped read and an atomic write. Unicode paths only
// (std::filesystem::path, W APIs). No SDK. The JSON conversion lives with each module (Settings, BuildStore,
// Offsets): this header carries no JSON type on purpose, so including it is cheap.
//
// Threads: free functions without shared state; safe from any thread. Two threads must not write the same
// path at the same time (the App writes settings.json and builds.json on its job thread, and on the render
// thread only while no such save is under way; the tree download and the .build file on the job thread only).
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace bp {

enum class FileStatus : uint8_t {
    Ok = 0,
    Missing,      // the file (or its folder) does not exist
    TooLarge,     // larger than the cap: nothing was read
    IoError       // open / read / write / replace failed (`error` has the Windows error)
};

struct FileRead {
    FileStatus status = FileStatus::IoError;
    std::string bytes;        // the whole file (a UTF-8 BOM is removed), "" unless status == Ok
    std::string error;        // English, "" when Ok or Missing

    bool Ok() const { return status == FileStatus::Ok; }
};

// Reads a whole file of at most maxBytes. Never throws.
FileRead ReadFileCapped(const std::filesystem::path& path, size_t maxBytes);

// The same for a file whose loss would cost the user something (settings.json, builds.json at start): an
// IoError is tried again for half a second, because a scanner, a backup or a sync tool may hold the file
// for a moment. Waits only while the file cannot be opened or read. Never throws.
inline constexpr int kLoadRetries = 5;
inline constexpr unsigned long kLoadRetryMs = 100;
FileRead ReadFilePatient(const std::filesystem::path& path, size_t maxBytes);

// Writes `bytes` as the whole content of `path`, atomically: the data goes to "<path>.tmp" in the same
// folder, is flushed, and then replaces the target (ReplaceFileW; a first write moves it into
// place), so a crash or a full disk leaves the previous file intact. Creates the parent folder.
// Returns false and sets `error` (English, may be null) on failure. Never throws.
bool WriteFileAtomic(const std::filesystem::path& path, std::string_view bytes, std::string* error);

// Puts a file the plugin could not use out of the way of the save that replaces it: `file` becomes
// `aside` (a name in the same folder). An `aside` from an earlier time is kept for one more generation as
// "<aside>.old" (replacing an older one; best effort: a copy that cannot be moved is replaced).
enum class AsideResult : uint8_t {
    Done = 0,     // moved, or there was no such file (any more)
    Folder,       // a folder has that name: left alone (WriteFileAtomic refuses it on its own)
    Failed        // it could not be moved and is still there: do not write over it (`winError` says why)
};
AsideResult MoveFileAside(const std::filesystem::path& file, const std::filesystem::path& aside, unsigned long* winError);

// Deletes a file. true when it is gone afterwards (also when it never existed). Never throws.
bool RemoveFile(const std::filesystem::path& path, std::string* error);

// Is the nesting of a JSON text within `maxDepth` (brackets outside strings)? For untrusted text, asked before the
// parser sees it.
bool JsonNestingWithin(std::string_view s, size_t maxDepth);

// The path as UTF-8 (for log lines and diagnostics). Never throws.
std::string PathUtf8(const std::filesystem::path& path);

} // namespace bp
