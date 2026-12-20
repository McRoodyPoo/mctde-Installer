#pragma once
//
// Extract: unzip a .zip payload into a destination folder (miniz-backed).
//
#include <string>

namespace mctde {

struct ExtractStats {
    size_t files = 0;
    size_t errors = 0;
    std::string firstError;   // what went wrong with the first failed entry ("" if none)
};

// Extract `zipPath` into `outDir` (creating directories, overwriting files,
// read-only ones included). Rejects unsafe entry paths (zip-slip). If the zip
// itself can't be read (or is empty) sets `err`; a problem with a single entry
// is counted in `errors` (with the first one described in `firstError`) and the
// rest is still extracted. Callers must check both: an archive that did not
// extract completely is a failed install, not a finished one.
ExtractStats extractZip(const std::string& zipPath, const std::string& outDir,
                        std::string& err);

// Cheap sanity check of a freshly downloaded zip: its directory can be read and
// lists at least one entry. Catches an HTML error page or a file cut short
// before anything is extracted over the game. false + err if not.
bool zipLooksValid(const std::string& zipPath, std::string& err);

// Extract the first entry whose file name (ignoring any folders, case-insensitive)
// is `baseName` to exactly `outPath`. Used to pull one program out of a release
// zip (mctde-Installer-windows.zip -> mctde-Installer.exe, ...). false + err if
// the zip can't be read or holds no such file.
bool extractZipEntry(const std::string& zipPath, const std::string& baseName,
                     const std::string& outPath, std::string& err);

} // namespace mctde
