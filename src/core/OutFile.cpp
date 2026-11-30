// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "core/OutFile.h"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <stdexcept>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/mount.h>
#endif

namespace fruit {

namespace fs = std::filesystem;

namespace {

std::error_code errnoCode(int e) {
    return e ? std::error_code(e, std::generic_category()) : std::make_error_code(std::errc::io_error);
}

std::string reason(const std::error_code& ec) { return ec ? ec.message() : std::string("unknown error"); }

bool present(const std::string& p) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(p, ec));
}

void removeQuietly(const std::string& p) noexcept {
    std::error_code ec;
    if (fs::remove(p, ec) || !present(p)) return;
    // A read-only file (Windows won't delete one): writable first.
    fs::permissions(p, fs::perms::owner_write, fs::perm_options::add, ec);
    fs::remove(p, ec);
}

std::string fileName(const std::string& p) { return fs::path(p).filename().string(); }

// A name next to `to` that nothing has yet: the old file waits there while
// the new one takes its place.
std::string asideName(const std::string& to) {
    std::string s = to + ".old";
    for (int i = 2; present(s); ++i) s = to + ".old" + std::to_string(i);
    return s;
}

#if defined(__APPLE__)
// Whether the file system holding `path` has no room for extended
// attributes of its own (FAT32, exFAT), so that macOS keeps them in
// "._<name>" files. No, when it can't tell.
bool attributesAside(const std::string& path) {
    struct statfs fs_info {};
    if (statfs(path.c_str(), &fs_info) != 0) return false;
    attrlist want{};
    want.bitmapcount = ATTR_BIT_MAP_COUNT;
    want.volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES;
    struct {
        u_int32_t length;
        vol_capabilities_attr_t caps;
    } __attribute__((aligned(4), packed)) got{};
    if (getattrlist(fs_info.f_mntonname, &want, &got, sizeof got, 0) != 0) return false;
    const u_int32_t native = VOL_CAP_INT_EXTENDED_ATTR;
    return (got.caps.valid[VOL_CAPABILITIES_INTERFACES] & native) != 0 &&
           (got.caps.capabilities[VOL_CAPABILITIES_INTERFACES] & native) == 0;
}
#endif

#if defined(_WIN32)
std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
#endif

}  // namespace

OutFile::OutFile(std::string path, Mode mode) : path_(std::move(path)), mode_(mode) {
    write_path_ = mode_ == Mode::Direct ? path_ : partPath(path_);
    f_ = std::fopen(write_path_.c_str(), "wb");
    if (!f_) {
        const int e = errno;
        throw std::system_error(errnoCode(e), "cannot write " + path_);
    }
}

OutFile::~OutFile() { discard(); }

void OutFile::fail(const char* what) {
    const int e = errno;
    discard();
    throw std::system_error(errnoCode(e), std::string(what) + " " + path_);
}

void OutFile::discard() noexcept {
    if (!f_) return;
    std::fclose(f_);
    f_ = nullptr;
    std::error_code ec;
    fs::remove(write_path_, ec);
}

void OutFile::write(const void* data, size_t bytes) {
    if (!f_) throw std::logic_error("write after commit: " + path_);
    if (bytes && std::fwrite(data, 1, bytes, f_) != bytes) fail("cannot write");
}

void OutFile::seek(std::int64_t offset) {
    if (!f_) throw std::logic_error("seek after commit: " + path_);
#if defined(_WIN32)
    if (_fseeki64(f_, offset, SEEK_SET) != 0) fail("cannot seek in");
#else
    if (fseeko(f_, static_cast<off_t>(offset), SEEK_SET) != 0) fail("cannot seek in");
#endif
}

void OutFile::commit(bool sync_to_device) {
    if (!f_) throw std::logic_error("commit twice: " + path_);
    if (std::fflush(f_) != 0) fail("cannot write");
#if !defined(_WIN32)
    if (sync_to_device) {
        const int fd = fileno(f_);
#if defined(F_FULLFSYNC)
        if (fcntl(fd, F_FULLFSYNC) != 0 && fsync(fd) != 0) fail("cannot flush");
#else
        if (fsync(fd) != 0) fail("cannot flush");
#endif
    }
#else
    // Windows: _commit writes the file's buffers through to the device (FlushFileBuffers).
    if (sync_to_device && _commit(_fileno(f_)) != 0) fail("cannot flush");
#endif
    std::FILE* f = f_;
    f_ = nullptr;
    if (std::fclose(f) != 0) {
        const int e = errno;
        std::error_code ec;
        fs::remove(write_path_, ec);
        throw std::system_error(errnoCode(e), "cannot write " + path_);
    }
    dropAppleDouble(write_path_);  // so no "._" file goes with it (macOS, on a FAT32 or exFAT drive)
    if (mode_ == Mode::Atomic) replaceFile(write_path_, path_);
}

std::string partPath(const std::string& path) { return path + ".part"; }

std::error_code renameFile(const std::string& from, const std::string& to) {
#if defined(_WIN32)
    // MoveFileEx replaces a file at `to` and, with write-through, returns once
    // the rename is on the drive. A virus scanner or the search indexer
    // looking at a file just written makes it fail for a moment.
    const std::wstring f = wide(from), t = wide(to);
    static constexpr DWORD kWaits[] = {10, 20, 40, 80, 160, 320, 500, 500, 500};  // ms, about 2 s in all
    DWORD e = 0;
    for (std::size_t attempt = 0;; ++attempt) {
        if (MoveFileExW(f.c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return {};
        e = GetLastError();
        const bool busy = e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION;
        if (!busy || attempt >= std::size(kWaits)) break;
        Sleep(kWaits[attempt]);
    }
    return std::error_code(static_cast<int>(e), std::system_category());
#else
    std::error_code ec;
    fs::rename(from, to, ec);
    return ec;
#endif
}

void replaceFile(const std::string& from, const std::string& to) { replaceFile(from, to, renameFile); }

void dropAppleDouble(const std::string& path) noexcept {
#if defined(__APPLE__)
    try {
        const fs::path p(path);
        const fs::path beside = p.parent_path() / ("._" + p.filename().string());
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(beside, ec))) return;
        if (!attributesAside(path)) return;  // there, it's a file of its own
        fs::remove(beside, ec);
    } catch (...) {
        // Only an untidy drive, never a failed save.
    }
#else
    (void)path;
#endif
}

namespace {

// replaceFile, all but its last step.
void putInPlace(const std::string& from, const std::string& to, const RenameFn& rename) {
    std::error_code ec;
    if (fs::is_directory(fs::symlink_status(to, ec))) {
        removeQuietly(from);
        throw std::runtime_error("cannot replace " + to + ": a folder has that name");
    }
    const bool had = present(to);
    std::error_code why = rename(from, to);
    if (!why) return;
    if (!had) {  // nothing there to keep
        removeQuietly(from);
        throw std::runtime_error("cannot save " + to + ": " + reason(why));
    }
    if (present(to)) {
        // Refused: move the old file aside, then give the new one its name.
        const std::string aside = asideName(to);
        if (!rename(to, aside)) {
            const std::error_code second = rename(from, to);
            if (!second) {
                removeQuietly(aside);
                return;
            }
            why = second;
            if (rename(aside, to))  // the old one can't go back either: both are kept
                throw std::runtime_error("cannot replace " + to + ": " + reason(why) + "; the old file is kept as " +
                                         fileName(aside) + " and the new one as " + fileName(from));
        }
    }
    if (present(to)) {  // the old file, as it was
        removeQuietly(from);
        throw std::runtime_error("cannot replace " + to + ": " + reason(why));
    }
    // The old file went, but the new one did not take its name: once more,
    // and if that fails too, the new one stays under its own.
    const std::error_code last = rename(from, to);
    if (!last) return;
    throw std::runtime_error("cannot save " + to + ": " + reason(last) + "; the new file is kept as " + fileName(from));
}

}  // namespace

void replaceFile(const std::string& from, const std::string& to, const RenameFn& rename) {
    putInPlace(from, to, rename);
    // A "._" file that came along with `from` (macOS, on a FAT32 or exFAT
    // drive). Not when the old file was kept: its own stays with it.
    dropAppleDouble(to);
}

}  // namespace fruit
