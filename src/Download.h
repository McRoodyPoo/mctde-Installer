#pragma once
//
// Download: stream an http(s) URL to a file via WinHTTP, with progress and a
// Google Drive large-file helper (handles the "can't scan for viruses" confirm
// page).
//
#include <cstdint>
#include <functional>
#include <string>

namespace mctde {

// progress(received, total): return false to cancel. total == 0 if unknown.
using ProgressFn = std::function<bool(uint64_t received, uint64_t total)>;

// Stream any http(s) URL to outPath (follows redirects). Succeeds only when the
// whole body arrived and was written to disk: an HTTP error, a dropped or
// cut-short transfer, an empty body or a full disk all return false with `err`
// set to a sentence fragment a player can read, and leave no file at outPath.
// `transient`, if given, is set to whether trying again could help (network
// trouble or a busy server) as opposed to a missing file or an unwritable disk.
bool downloadUrl(const std::string& url, const std::string& outPath,
                 std::string& err, const ProgressFn& progress = {},
                 bool* transient = nullptr);

// Download a Google Drive file by its file id, working around the large-file
// confirm interstitial.
bool downloadGoogleDrive(const std::string& fileId, const std::string& outPath,
                         std::string& err, const ProgressFn& progress = {});

} // namespace mctde
