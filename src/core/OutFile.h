// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#pragma once
// Binary output files that report every failure (a full disk or a pulled USB
// stick must not leave a silently truncated file).
//
// With `atomic`, data goes to "<path>.part" and only replaces `path` when
// commit() succeeds (by replaceFile below); if the object is destroyed first
// (an exception, a cancelled job) the partial file is deleted. `Staged` is
// the same, except that commit() leaves the finished file at "<path>.part":
// its caller reads it back first, then puts it in place with replaceFile.
//
// Write errors throw std::system_error, so a full drive can be told apart.

#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <system_error>
#include <utility>

namespace fruit {

class OutFile {
public:
    enum class Mode { Direct, Atomic, Staged };
    explicit OutFile(std::string path, Mode mode = Mode::Direct);
    OutFile(std::string path, bool atomic) : OutFile(std::move(path), atomic ? Mode::Atomic : Mode::Direct) {}
    ~OutFile();
    OutFile(const OutFile&) = delete;
    OutFile& operator=(const OutFile&) = delete;

    void write(const void* data, size_t bytes);
    void seek(std::int64_t offset);  // absolute position (64-bit: Windows' long is 32)
    // Flushes, forces the data onto the device (fsync; F_FULLFSYNC on macOS; _commit on Windows)
    // and closes, with no "._" file left beside it (dropAppleDouble). For atomic files, then
    // puts the file in place of `path` (replaceFile).
    void commit(bool sync_to_device = false);

    const std::string& path() const { return path_; }
    // Where the data is written: `path`, or "<path>.part".
    const std::string& writePath() const { return write_path_; }

private:
    [[noreturn]] void fail(const char* what);
    void discard() noexcept;

    std::string path_;       // final path
    std::string write_path_; // path being written (".part" when atomic or staged)
    Mode mode_;
    std::FILE* f_ = nullptr;
};

// "<path>.part": where an atomic or staged OutFile writes the file for `path`.
std::string partPath(const std::string& path);

// Puts the finished file `from` in the place of `to`, in the same folder,
// replacing a file already there. The new file is whole before anything
// happens to the old one, and the old one is never lost: when it can't be
// replaced it is kept as it was, `from` is removed, and this throws with the
// reason. A rename over the old file comes first (all at once, where the
// file system can). Where that is refused (on Windows while another program
// has the old file open; on a file system that won't rename over a file),
// the old file is moved aside, the new one takes its name, and the old one
// is deleted, or put back if the new one could not take its name. If even
// that fails, both files are kept and the message says under which names.
// A folder at `to` is never replaced. Once the new file is in place, a "._"
// file that came along with it goes (dropAppleDouble).
void replaceFile(const std::string& from, const std::string& to);

// One rename of `from` to `to`, replacing a file at `to` where the system
// allows; the error, if any. On Windows a rename refused while another
// program (a virus scanner, the search indexer) has one of the files open
// is tried again for up to about two seconds.
std::error_code renameFile(const std::string& from, const std::string& to);

// replaceFile with its renames done by `rename` (tests stand in for a file
// system that refuses some of them).
using RenameFn = std::function<std::error_code(const std::string& from, const std::string& to)>;
void replaceFile(const std::string& from, const std::string& to, const RenameFn& rename);

// On a drive whose file system can't hold a file's extended attributes
// (FAT32 and exFAT, as on USB sticks), macOS keeps them in a hidden file
// beside it, "._<name>", and it gives every file an app writes one (the
// com.apple.provenance attribute, which can't be removed). A printer lists
// "._print.goo" as a print of its own, one that won't print. This deletes
// the one beside `path`, if there is one, which takes the attributes with
// it. OutFile does so once a file is written and closed, and replaceFile
// once a file is in its place. Opening the file for writing again would
// bring it back; reading it doesn't. Where the file system keeps attributes
// itself, and on other systems, a "._<name>" file is a file like any other,
// and this leaves it alone.
void dropAppleDouble(const std::string& path) noexcept;

}  // namespace fruit
