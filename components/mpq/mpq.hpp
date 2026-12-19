// SPDX-License-Identifier: GPL-3.0-or-later
// D2Decomp MPQ reader — thin RAII wrapper over StormLib.
//
// Two types: Archive (one .mpq) and Stack (search across many in push order,
// first-match wins). Priority ordering matches the D2 model documented in
// research: patch archives pushed first, base archives after.
//
// Header-only. No exceptions on missing files — use try_read; read() throws
// only when the file exists but the read itself fails (I/O error, decompress
// failure). Constructor throws when the archive won't open at all.
#pragma once

#include "bnpatch.hpp"

#include <log.hpp>

#include <StormLib.h>
#include <StormPort.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace d2d::mpq {

// What the archives were asked for since the last take(), the main thread's apart from the
// workers': how many files, how long the reads took, how much of that the main thread spent
// waiting for a worker's read to let go of the archives, and the first few names. For a slow
// frame's report.
struct ReadStats {
    std::mutex mutex;
    struct Side { std::uint32_t files = 0; std::uint64_t ns = 0, wait_ns = 0; std::string names; };
    Side main, other;
    struct Taken { Side main, other; std::uint32_t files; std::uint64_t ns; };
    Taken take() {
        const std::scoped_lock lock(mutex);
        Taken taken{ std::move(main), std::move(other), main.files + other.files, main.ns + other.ns };
        main = {}; other = {};
        return taken;
    }
    void add(bool on_main, std::string_view name, std::uint64_t ns, std::uint64_t wait_ns) {
        const std::scoped_lock lock(mutex);
        auto& side = on_main ? main : other;
        ++side.files; side.ns += ns; side.wait_ns += wait_ns;
        if (side.names.size() < 160) { side.names += side.names.empty() ? "" : ", "; side.names += name.substr(name.find_last_of("\\/") + 1); }
    }
};
inline ReadStats g_read_stats;

// The thread that draws: its reads go first. A worker's read (a level being built, an animation)
// goes in pieces and steps aside between them while the main thread waits for the archives:
// the main thread once waited 300 ms for a level's tile file to finish reading.
inline std::thread::id g_main_thread = std::this_thread::get_id();
inline void mark_main_thread() { g_main_thread = std::this_thread::get_id(); }
inline std::atomic<int> g_main_waiting{ 0 };
// A worker whose reads the player waits on (the animation worker): other workers let it in before
// their next file (g_urgent_waiting), but only the main thread makes them stop in the middle of one.
inline thread_local bool t_urgent_reads = false;
inline std::atomic<int> g_urgent_waiting{ 0 };
// Set by Stack::try_read on a worker for the read under way: called between pieces of a file.
inline thread_local const std::function<void()>* t_between_pieces = nullptr;

// A file opened for streaming reads (videos: the D2 intro is 94 MB).
// Only for plain archive files, not installer entries.
// A file streamed from an archive (a StormLib handle) or, under -direct, a loose one on disk.
class File {
public:
    File() = default;
    explicit File(HANDLE file) : file_(file) {}
    // A loose file on disk; none when it won't open (removed or unreadable since the folder was listed).
    static std::optional<File> loose(const std::filesystem::path& path) {
        File file;
        file.loose_ = std::make_unique<std::ifstream>(path, std::ios::binary);
        std::error_code error;
        file.loose_size_ = std::filesystem::file_size(path, error);
        if (!*file.loose_ || error) return std::nullopt;
        return file;
    }
    File(File&& other) noexcept
        : file_(std::exchange(other.file_, nullptr)), loose_(std::move(other.loose_)), loose_size_(std::exchange(other.loose_size_, 0)) {}
    File& operator=(File&& other) noexcept {
        if (this != &other) {
            close();
            file_ = std::exchange(other.file_, nullptr);
            loose_ = std::move(other.loose_);
            loose_size_ = std::exchange(other.loose_size_, 0);
        }
        return *this;
    }
    ~File() { close(); }
    [[nodiscard]] std::uint64_t size() const {
        if (loose_) return loose_size_;
        DWORD high = 0;
        const DWORD low = SFileGetFileSize(file_, &high);
        return std::uint64_t(high) << 32 | low;
    }
    // Bytes read (0 at the end).
    std::size_t read(void* buf, std::size_t count) {
        if (loose_) {
            loose_->read(static_cast<char*>(buf), std::streamsize(count));
            return std::size_t(loose_->gcount());
        }
        DWORD got = 0;
        SFileReadFile(file_, buf, DWORD(count), &got, nullptr);
        return got;
    }
    // Absolute position; returns the new one.
    std::uint64_t seek(std::uint64_t pos) {
        if (loose_) {
            loose_->clear();
            loose_->seekg(std::streamoff(std::min(pos, loose_size_)));
            return std::uint64_t(loose_->tellg());
        }
        LONG high = LONG(pos >> 32);
        return SFileSetFilePointer(file_, LONG(pos & 0xffffffffu), &high, FILE_BEGIN) | std::uint64_t(DWORD(high)) << 32;
    }
private:
    void close() { if (file_) SFileCloseFile(file_); file_ = nullptr; loose_.reset(); }
    HANDLE file_ = nullptr;
    std::unique_ptr<std::ifstream> loose_;
    std::uint64_t loose_size_ = 0;
};

class Archive {
public:
    explicit Archive(const std::filesystem::path& path) {
        // StormLib's TCHAR is wchar_t on Windows when UNICODE is defined, char otherwise.
        // Lookups are by name (hash), so the (listfile) / (attributes) StormLib
        // would parse on open aren't needed: skipping them took startup's
        // game data from ~900 ms to ~180 ms.
        if (!SFileOpenArchive(path.string<TCHAR>().c_str(), 0,
                              MPQ_OPEN_READ_ONLY | STREAM_FLAG_READ_ONLY | MPQ_OPEN_NO_LISTFILE | MPQ_OPEN_NO_ATTRIBUTES,
                              &handle_)) {
            throw std::runtime_error("MPQ open failed: " + path.string());
        }
    }
    ~Archive() { if (handle_) SFileCloseArchive(handle_); }

    Archive(const Archive&) = delete;
    Archive& operator=(const Archive&) = delete;

    Archive(Archive&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)), remap_(std::move(other.remap_)),
          loose_(std::move(other.loose_)) {}

    Archive& operator=(Archive&& other) noexcept {
        if (this != &other) {
            if (handle_) SFileCloseArchive(handle_);
            handle_ = std::exchange(other.handle_, nullptr);
            remap_ = std::move(other.remap_);
            loose_ = std::move(other.loose_);
        }
        return *this;
    }

    // The loose files under a folder, read as if they were an archive:
    // <root>/data/global/excel/Armor.txt answers
    // "data\global\excel\armor.txt", names matched case-insensitively as
    // Windows does. game.exe's -direct (switches.md "-direct and -txt").
    // The folder is listed once; a file added later isn't seen.
    // From #867 (jarvis-jhk).
    [[nodiscard]] static Archive directory(const std::filesystem::path& root) {
        Archive archive;
        std::error_code error;
        if (!std::filesystem::is_directory(root, error))
            throw std::runtime_error("not a folder: " + root.string());
        for (auto entry = std::filesystem::recursive_directory_iterator(root, error);
             !error && entry != std::filesystem::recursive_directory_iterator(); entry.increment(error)) {
            std::error_code kind;
            if (!entry->is_regular_file(kind)) {
                // A dangling link has nothing to read; any other failure would hide a mod's file behind its MPQ copy.
                if (kind && kind != std::errc::no_such_file_or_directory)
                    throw std::runtime_error("can't read " + entry->path().string() + ": " + kind.message());
                continue;
            }
            const auto relative = entry->path().lexically_relative(root).generic_u8string();
            archive.loose_.emplace(key(std::string_view(reinterpret_cast<const char*>(relative.data()), relative.size())), entry->path());
        }
        // A folder it couldn't read would leave its files to the MPQs unseen.
        if (error) throw std::runtime_error("can't list " + root.string() + ": " + error.message());
        archive.loose_.emplace(std::string(), root);   // marks a folder even when it is empty
        return archive;
    }

    [[nodiscard]] bool is_directory() const noexcept { return !loose_.empty(); }
    [[nodiscard]] std::size_t loose_files() const noexcept { return loose_.empty() ? 0 : loose_.size() - 1; }

    // A Blizzard patch installer (LODPatch_114d.exe: an MPQ appended to an
    // exe) read as the patch_d2.mpq it would install. Files sit flat in the
    // archive; patch.lst maps game paths to them
    // ("data\global\excel\armor.txt;armor.txt;0x0", ENG patchstring.tbl =
    // patchstring~01.tbl)
    // and each carries a 24-byte header:
    //   u16 size (24), u8 4, u8 stored (1 = raw, 0 = delta),
    //   u32 CRC-32 of the base file, u32 base size, u32 output size,
    //   u64 filetime.
    // Raw entries (stored = 1) come back directly; the rest are BNUpdate
    // deltas against the same file in the base MPQs, which Stack applies
    // (bnpatch.hpp) — Archive alone can't see the base.
    [[nodiscard]] static Archive installer(const std::filesystem::path& path) {
        Archive archive(path);
        const auto lst = archive.try_read("patch.lst");
        if (!lst) throw std::runtime_error("not a patch installer: " + path.string());
        std::string_view all(reinterpret_cast<const char*>(lst->data()), lst->size());
        while (!all.empty()) {
            auto line = all.substr(0, all.find('\n'));
            all.remove_prefix(std::min(all.size(), line.size() + 1));
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            const auto first_semicolon = line.find(';');
            if (first_semicolon == line.npos) continue;
            const auto second_semicolon = line.find(';', first_semicolon + 1);
            archive.remap_.emplace(key(line.substr(0, first_semicolon)),
                             std::string(line.substr(first_semicolon + 1, second_semicolon == line.npos ? second_semicolon : second_semicolon - first_semicolon - 1)));
        }
        return archive;
    }

    [[nodiscard]] bool is_installer() const noexcept { return !remap_.empty(); }

    [[nodiscard]] bool installer_lists(std::string_view name) const { return remap_.contains(key(name)); }

    // Installer only: the entry for a game path, 24-byte header included.
    [[nodiscard]] std::optional<std::vector<std::byte>>
    installer_entry(std::string_view name) const {
        const auto found = remap_.find(key(name));
        if (found == remap_.end()) return std::nullopt;
        return read_raw(found->second);
    }

    [[nodiscard]] bool contains(std::string_view name) const {
        if (!loose_.empty()) return !name.empty() && loose_.contains(key(name));
        if (!remap_.empty()) return try_read(name).has_value();
        return SFileHasFile(handle_, std::string(name).c_str());
    }

    // Returns the decompressed file bytes. Throws if the file is missing OR
    // the read fails — callers who tolerate absence should use try_read.
    [[nodiscard]] std::vector<std::byte> read(std::string_view name) const {
        auto data = try_read(name);
        if (!data) throw std::runtime_error("MPQ file not found: " + std::string(name));
        return std::move(*data);
    }

    [[nodiscard]] std::optional<std::vector<std::byte>>
    try_read(std::string_view name) const {
        if (!loose_.empty()) {
            const auto found = name.empty() ? loose_.end() : loose_.find(key(name));
            if (found == loose_.end()) return std::nullopt;
            std::ifstream file(found->second, std::ios::binary);
            std::vector<std::byte> bytes;
            if (file) {
                file.seekg(0, std::ios::end);
                bytes.resize(std::size_t(file.tellg()));
                file.seekg(0);
                file.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()));
            }
            if (!file) throw std::runtime_error("read failed: " + found->second.string());
            return bytes;
        }
        if (!remap_.empty()) {
            const auto found = remap_.find(key(name));
            if (found == remap_.end()) return std::nullopt;
            auto raw = read_raw(found->second);
            if (!raw || raw->size() < 24) return std::nullopt;
            const auto byte_at = [&](std::size_t offset) { return std::uint8_t((*raw)[offset]); };
            const std::uint32_t len = byte_at(12) | byte_at(13) << 8 | byte_at(14) << 16 | std::uint32_t(byte_at(15)) << 24;
            if ((byte_at(0) | byte_at(1) << 8) != 24 || byte_at(3) != 1 || 24 + std::size_t(len) > raw->size())
                return std::nullopt;   // compressed entry: not decodable yet
            return std::vector<std::byte>(raw->begin() + 24, raw->begin() + 24 + len);
        }
        return read_raw(name);
    }

    // For streaming: an archive's entry, or a folder's loose file (-direct: a video or music file over the MPQ's).
    [[nodiscard]] std::optional<File> open(std::string_view name) const {
        if (!loose_.empty()) {
            const auto found = name.empty() ? loose_.end() : loose_.find(key(name));
            if (found == loose_.end()) return std::nullopt;
            return File::loose(found->second);
        }
        if (!remap_.empty()) return std::nullopt;
        HANDLE file{};
        if (!SFileOpenFileEx(handle_, std::string(name).c_str(), 0, &file)) return std::nullopt;
        return File(file);
    }

    // Case/slash-insensitive lookup key, like MPQ name hashing.
    static std::string key(std::string_view name) {
        std::string normalised(name);
        for (auto& letter : normalised) letter = letter == '/' ? '\\' : char(std::tolower((unsigned char)letter));
        return normalised;
    }

private:
    Archive() = default;

    [[nodiscard]] std::optional<std::vector<std::byte>>
    read_raw(std::string_view name) const {
        const std::string namez(name);
        HANDLE file{};
        if (!SFileOpenFileEx(handle_, namez.c_str(), 0, &file)) {
            // StormLib 9.31 renamed its error accessor. Its Windows DLL doesn't
            // export the new name (DllMain.def), which there only wraps the
            // Win32 error anyway. An existence check cannot distinguish a
            // corrupt entry from a missing one: it runs the same validation as
            // the open.
#if !defined(_WIN32) && STORMLIB_VERSION >= 0x091F
            if (SErrGetLastError() == ERROR_FILE_NOT_FOUND) return std::nullopt;
#else
            if (::GetLastError() == ERROR_FILE_NOT_FOUND) return std::nullopt;
#endif
            throw std::runtime_error("MPQ open failed: " + namez);
        }
        const DWORD size = SFileGetFileSize(file, nullptr);
        std::vector<std::byte> buf(size);
        bool ok = true;
        // A worker's read in pieces, the main thread let in between them (t_between_pieces).
        constexpr DWORD kPiece = 32 * 1024;
        for (DWORD at = 0; ok && at < size;) {
            const DWORD want = t_between_pieces ? std::min(kPiece, size - at) : size - at;
            DWORD got = 0;
            ok = SFileReadFile(file, buf.data() + at, want, &got, nullptr) && got == want;
            at += got;
            if (ok && at < size && t_between_pieces) (*t_between_pieces)();
        }
        SFileCloseFile(file);
        if (!ok) throw std::runtime_error("MPQ read failed: " + namez);
        return buf;
    }

    HANDLE handle_ = nullptr;
    std::unordered_map<std::string, std::string> remap_;   // installer only
    std::unordered_map<std::string, std::filesystem::path> loose_;   // folder only: key -> file
};

// Every file in the archive at `path` read through, decompressed, and
// checked against its sector CRCs / (attributes) CRC32 and MD5 where the
// archive has them (SFileVerifyFile; of D2's, only d2exp, d2xtalk and
// d2xmusic carry (attributes), CRC32s only). Names unknown to the archive's
// listfile (d2video.mpq has none) come back as StormLib's File00000000.xxx.
// `progress` gets each file's packed size; false from it stops early.
// Throws when the archive won't open.
struct Verified {
    std::size_t files = 0;
    std::vector<std::string> damaged;
};
[[nodiscard]] inline Verified verify(const std::filesystem::path& path,
                                     const std::function<bool(std::uint64_t)>& progress) {
    HANDLE archive{};
    if (!SFileOpenArchive(path.string<TCHAR>().c_str(), 0, MPQ_OPEN_READ_ONLY | STREAM_FLAG_READ_ONLY, &archive))
        throw std::runtime_error("MPQ open failed: " + path.string());
    Verified result;
    SFILE_FIND_DATA found{};
    HANDLE find = SFileFindFirstFile(archive, "*", &found, nullptr);
    for (bool more = find != nullptr; more; more = SFileFindNextFile(find, &found)) {
        const std::string_view name = found.cFileName;
        if (name == "(listfile)" || name == "(attributes)" || name == "(signature)") continue;
        ++result.files;
        // LoD's (attributes) CRC32s for WAVs are of the WAV before its lossy
        // ADPCM packing, so they never match (bugs.md); the read still counts.
        const DWORD ignore = name.ends_with(".wav") || name.ends_with(".WAV") ? VERIFY_FILE_CHECKSUM_ERROR : 0;
        if (SFileVerifyFile(archive, found.cFileName, SFILE_VERIFY_ALL) & VERIFY_FILE_ERROR_MASK & ~ignore)
            result.damaged.emplace_back(name);
        if (!progress(found.dwCompSize)) break;
    }
    if (find) SFileFindClose(find);
    SFileCloseArchive(archive);
    return result;
}

class Stack {
public:
    // Highest priority first. D2 pushes patch_d2.mpq before base archives.
    void push(const std::filesystem::path& path) { const std::scoped_lock lock(shared_->mutex); shared_->archives.emplace_back(path); shared_->sources.emplace_back(path, Kind::mpq); }
    void push_installer(const std::filesystem::path& path) {
        const std::scoped_lock lock(shared_->mutex);
        shared_->archives.push_back(Archive::installer(path));
        shared_->sources.emplace_back(path, Kind::installer);
    }
    // A folder of loose files (Archive::directory).
    void push_directory(const std::filesystem::path& path) {
        const std::scoped_lock lock(shared_->mutex);
        shared_->archives.push_back(Archive::directory(path));
        shared_->sources.emplace_back(path, Kind::directory);
    }
    // Files served before every archive, by name (matched as an archive's are): the compiled tables read
    // back as their .txt (txtbin, gamedata_load).
    void overlay(const std::unordered_map<std::string, std::vector<std::byte>>& files) {
        auto keyed = std::make_shared<std::unordered_map<std::string, std::vector<std::byte>>>();
        for (const auto& [name, bytes] : files) keyed->emplace(Archive::key(name), bytes);
        overlay_ = std::move(keyed);
    }
    // The same archives for another thread. StormLib's handles aren't safe
    // to use from two threads at once, and opening every archive again
    // costs its tables again (9 MB for the game's six), so the copy shares
    // the handles and every read takes the stack's lock.
    [[nodiscard]] Stack reopen() const { return *this; }

    [[nodiscard]] bool empty() const noexcept { return shared_->archives.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return shared_->archives.size(); }

    // Whether some archive has the file. Remembered (a composite asks after the same layers each time it
    // loads); the stack's lock taken as try_read takes it, so the main thread asking isn't left behind a
    // worker's whole read. An installer answers from its list: it lists a delta for a file the archives
    // under it have, and reading it through (applying the delta) only to say yes cost the whole file.
    [[nodiscard]] bool contains(std::string_view name) const {
        const std::string key = Archive::key(name);
        if (overlay_ && overlay_->contains(key)) return true;
        {
            const std::scoped_lock known_lock(shared_->known_mutex);
            if (const auto found = shared_->known.find(key); found != shared_->known.end()) return found->second;
        }
        const bool on_main = std::this_thread::get_id() == g_main_thread;
        if (on_main) g_main_waiting.fetch_add(1, std::memory_order_acq_rel);
        bool there = false;
        {
            const std::scoped_lock lock(shared_->mutex);
            if (on_main) g_main_waiting.fetch_sub(1, std::memory_order_acq_rel);
            for (const auto& archive : shared_->archives)
                if (archive.is_installer() ? archive.installer_lists(name) : archive.contains(name)) { there = true; break; }
        }
        const std::scoped_lock known_lock(shared_->known_mutex);
        shared_->known.emplace(key, there);
        return there;
    }

    [[nodiscard]] std::vector<std::byte> read(std::string_view name) const {
        auto data = try_read(name);
        if (!data) throw std::runtime_error((shared_->failed.contains(Archive::key(name)) ? "MPQ read failed: " : "MPQ stack: file not found: ")
                                            + std::string(name));
        return std::move(*data);
    }

    // First archive that has the file wins. An installer's delta entry is
    // applied to the file from the archives below it; when that base
    // doesn't match (CRC/size), the lookup falls through to the base unless
    // strict_installer is set for patch generation.
    // A file that's there but won't read (a damaged MPQ) is logged once and
    // from then on is missing: no retry each time a sound or frame wants it.
    [[nodiscard]] std::optional<std::vector<std::byte>>
    try_read(std::string_view name, bool strict_installer = false) const {
        if (overlay_)
            if (const auto found = overlay_->find(Archive::key(name)); found != overlay_->end()) return found->second;
        using Clock = std::chrono::steady_clock;
        const auto asked = Clock::now();
        const bool on_main = std::this_thread::get_id() == g_main_thread;
        // A worker lets a waiting main thread in first (bounded: a quarter second, never stuck behind it).
        const auto let_main_in = [] {
            for (int waited = 0; waited < 250 && g_main_waiting.load(std::memory_order_acquire) > 0; ++waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        const bool urgent = on_main || t_urgent_reads;
        auto& waiting = on_main ? g_main_waiting : g_urgent_waiting;
        if (urgent) waiting.fetch_add(1, std::memory_order_acq_rel);
        else {
            let_main_in();
            for (int waited = 0; waited < 100 && g_urgent_waiting.load(std::memory_order_acquire) > 0; ++waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::unique_lock lock(shared_->mutex);
        if (urgent) waiting.fetch_sub(1, std::memory_order_acq_rel);
        const auto locked = Clock::now();
        struct Done {
            std::string_view name; bool on_main; Clock::time_point asked, locked;
            ~Done() {
                const auto ns = [](auto span) { return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(span).count()); };
                g_read_stats.add(on_main, name, ns(Clock::now() - asked), ns(locked - asked));
            }
        } done{ name, on_main, asked, locked };
        const std::function<void()> step_aside = [&] {
            if (g_main_waiting.load(std::memory_order_acquire) == 0) return;
            lock.unlock();
            let_main_in();
            lock.lock();
        };
        // Only the outermost read of this thread steps aside (the lock is recursive).
        static thread_local int depth = 0;
        struct Depth { const std::function<void()>* before; Depth(bool aside, const std::function<void()>* step) : before(t_between_pieces) { ++depth; if (aside && depth == 1) t_between_pieces = step; else t_between_pieces = nullptr; } ~Depth() { --depth; t_between_pieces = before; } } piece_guard(!on_main, &step_aside);
        if (shared_->failed.contains(Archive::key(name))) return std::nullopt;
        try {
            return find(name, strict_installer);
        } catch (const InstallerMismatch& error) {   // not damage: a later plain read still gets the base
            d2d::log::warn("{}.", error.what());
            return std::nullopt;
        } catch (const std::bad_alloc&) {            // not damage either: out of memory. Never marked failed (the file was then
            if (!on_main) throw;                      // never read again: black tiles); a level's build gives memory back, tries again
            d2d::log::warn("{}: out of memory", name);
            return std::nullopt;
        } catch (const std::exception& error) {
            shared_->failed.insert(Archive::key(name));
            d2d::log::warn("{}. A damaged MPQ? Run Verify files in the launcher. Not read again this run.", error.what());
            return std::nullopt;
        }
    }

    // There but unreadable: try_read logged it already.
    [[nodiscard]] bool failed(std::string_view name) const { const std::scoped_lock lock(shared_->mutex); return shared_->failed.contains(Archive::key(name)); }

    // First plain archive that has the file, for streaming. The File reads
    // outside the stack's lock: only where no other thread reads this stack.
    [[nodiscard]] std::optional<File> open(std::string_view name) const {
        const std::scoped_lock lock(shared_->mutex);
        for (const auto& archive : shared_->archives)
            if (auto file = archive.open(name)) return file;
        return std::nullopt;
    }

private:
    // A strict read's listed delta that doesn't apply; the files themselves read fine.
    struct InstallerMismatch : std::runtime_error { using std::runtime_error::runtime_error; };

    [[nodiscard]] std::optional<std::vector<std::byte>>
    find(std::string_view name, bool strict_installer) const {
        for (std::size_t i = 0; i < shared_->archives.size(); ++i) {
            const auto& archive = shared_->archives[i];
            if (auto data = archive.try_read(name)) return data;
            if (!archive.is_installer()) continue;
            const auto entry = archive.installer_entry(name);
            if (!entry) {
                if (strict_installer && archive.installer_lists(name)) throw InstallerMismatch("installer entry missing: " + std::string(name));
                continue;
            }
            for (std::size_t j = i + 1; j < shared_->archives.size(); ++j)
                if (auto base = shared_->archives[j].try_read(name)) {
                    if (auto out = bnpatch::apply(*entry, *base)) return out;
                    break;
                }
            if (strict_installer) throw InstallerMismatch("installer delta failed: " + std::string(name));
        }
        return std::nullopt;
    }

    enum class Kind { mpq, installer, directory };
    struct Shared {
        std::recursive_mutex mutex;
        std::vector<Archive> archives;
        std::vector<std::pair<std::filesystem::path, Kind>> sources;   // what was pushed
        // Keys of files that failed to read.
        std::unordered_set<std::string> failed;
        std::mutex known_mutex;                                  // contains()'s answers
        std::unordered_map<std::string, bool> known;
    };
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
    std::shared_ptr<const std::unordered_map<std::string, std::vector<std::byte>>> overlay_;   // overlay()
};
}  // namespace d2d::mpq
