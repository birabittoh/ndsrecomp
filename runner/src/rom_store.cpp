#include "rom_store.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif !defined(__SWITCH__)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "progress.h"
#include "rom_folder.h"
#include "sha1.h"

namespace fs = std::filesystem;

namespace {

constexpr const char* kConverted = "converted.nds";
constexpr const char* kStamp = "converted.txt";
constexpr const char* kWork = "converting";
constexpr const char* kKeep = "keep.txt";
constexpr const char* kOriginal = "original.nds";  // player_launch.cpp's
constexpr size_t kChunk = 4u * 1024u * 1024u;

// The part of the progress bar a step covers. The steps come one after another
// and the bar goes once from 0 to 1.
struct Span {
    double from, to;
    Span part(double a, double b) const {
        return {from + (to - from) * a, from + (to - from) * b};
    }
    void start() const { nds_progress_stage(from, to); }
};
// The rest is the load that follows.
constexpr Span kPreparing{0, 0.95}, kLoading{0.95, 1};

std::string hash(const std::vector<uint8_t>& bytes) {
    return gba::sha1(bytes.data(), bytes.size()).hex();
}

bool is_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

// Calls `chunk(at, size)` over `size` bytes until it fails.
template <typename Chunk>
bool in_chunks(size_t size, const Chunk& chunk) {
    for (size_t at = 0; at < size;) {
        const size_t part = std::min(kChunk, size - at);
        if (!chunk(at, part)) return false;
        at += part;
        nds_progress_step(at, size);
    }
    return true;
}

bool read_image(const fs::path& path, std::vector<uint8_t>* bytes) {
    std::error_code ec;
    const uint64_t size = fs::file_size(path, ec);
    if (ec || size < 0x200u || size > 0x80000000ull) return false;
    std::FILE* in = std::fopen(path.string().c_str(), "rb");
    if (!in) return false;
    std::setvbuf(in, nullptr, _IONBF, 0);  // straight into `bytes`
    bytes->resize(static_cast<size_t>(size));
    const bool ok = in_chunks(bytes->size(), [&](size_t at, size_t part) {
        return std::fread(bytes->data() + at, 1, part, in) == part;
    });
    std::fclose(in);
    if (!ok) bytes->clear();
    return ok;
}

bool read_rom(const fs::path& path, std::vector<uint8_t>* bytes) {
    if (!read_image(path, bytes)) return false;
    nds_rom_untrim(bytes);
    return true;
}

bool same_file(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (fs::equivalent(a, b, ec)) return true;
    const uint64_t size = fs::file_size(a, ec);
    if (ec || size != fs::file_size(b, ec) || ec) return false;
    std::ifstream first(a, std::ios::binary), second(b, std::ios::binary);
    std::vector<char> x(kChunk), y(kChunk);
    for (uint64_t at = 0; at < size;) {
        const auto part = static_cast<std::streamsize>(
            std::min<uint64_t>(kChunk, size - at));
        if (!first.read(x.data(), part) || !second.read(y.data(), part) ||
            std::memcmp(x.data(), y.data(), static_cast<size_t>(part)) != 0)
            return false;
        at += static_cast<uint64_t>(part);
    }
    return true;
}

// Writes `<path>.partial`, reads it back, and only then puts it at `path`.
bool write_image(const fs::path& path, const std::vector<uint8_t>& bytes,
                 const Span& span) {
    std::error_code ec;
    span.part(0, 0.6).start();
    fs::path partial = path;
    partial += ".partial";
    std::FILE* file = std::fopen(partial.string().c_str(), "wb");
    bool ok = file != nullptr;
    if (file) {
        std::setvbuf(file, nullptr, _IONBF, 0);
        ok = in_chunks(bytes.size(), [&](size_t at, size_t part) {
            return std::fwrite(bytes.data() + at, 1, part, file) == part;
        });
        ok = std::fclose(file) == 0 && ok;
    }
    if (ok) {
        span.part(0.6, 1).start();
        file = std::fopen(partial.string().c_str(), "rb");
        ok = file != nullptr;
        if (file) {
            std::setvbuf(file, nullptr, _IONBF, 0);
            std::vector<uint8_t> back(kChunk);
            ok = in_chunks(bytes.size(), [&](size_t at, size_t part) {
                return std::fread(back.data(), 1, part, file) == part &&
                       std::memcmp(back.data(), bytes.data() + at, part) == 0;
            });
            std::fclose(file);
        }
    }
    if (ok) {
        fs::rename(partial, path, ec);
        ok = !ec;
    }
    if (!ok) fs::remove(partial, ec);
    return ok;
}

// What tells one release's ROM from another's without reading it all: its
// header. Empty when there is no such file.
std::string header_hash(const fs::path& rom) {
    std::ifstream in(rom, std::ios::binary);
    std::vector<uint8_t> header(0x200);
    if (!in.read(reinterpret_cast<char*>(header.data()),
                 static_cast<std::streamsize>(header.size())))
        return {};
    return hash(header);
}

// Held by the one process that changes assets/ (`--instance N` runs several);
// the system lets go of it when a process ends. The Switch runs only one.
class ProcessLock {
public:
    explicit ProcessLock(const fs::path& path) {
#if defined(_WIN32)
        for (;; waited_ = true, Sleep(50)) {
            file_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                OPEN_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE,
                                nullptr);
            if (file_ != INVALID_HANDLE_VALUE ||
                GetLastError() != ERROR_SHARING_VIOLATION)
                return;
        }
#elif !defined(__SWITCH__)
        file_ = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (file_ < 0 || flock(file_, LOCK_EX | LOCK_NB) == 0) return;
        waited_ = true;
        flock(file_, LOCK_EX);
#else
        (void)path;
#endif
    }
    ~ProcessLock() {
#if defined(_WIN32)
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
#elif !defined(__SWITCH__)
        if (file_ >= 0) close(file_);
#endif
    }
    ProcessLock(const ProcessLock&) = delete;
    ProcessLock& operator=(const ProcessLock&) = delete;
    // Another process had it: things may be done by now.
    bool waited() const { return waited_; }

private:
#if defined(_WIN32)
    HANDLE file_ = INVALID_HANDLE_VALUE;
#elif !defined(__SWITCH__)
    int file_ = -1;
#endif
    bool waited_ = false;
};

struct Stamp {
    std::string source_header, sha1, identity, prepared;
};

bool read_stamp(const NdsRomStore& store, Stamp* stamp) {
    std::ifstream in(store.assets / kStamp);
    if (!(in >> stamp->source_header >> stamp->sha1 >> stamp->identity))
        return false;
    in >> stamp->prepared;  // absent when nothing was prepared
    return true;
}

// Data the title's step prepared in another version of the program.
bool outdated(const NdsRomStore& store, const std::string& prepared) {
    return !prepared.empty() && prepared != store.prepared_version;
}

// assets/converted.nds is for this build and for the ROM that is there now
// (or for the one that was, if it has been removed).
bool converted_usable(const NdsRomStore& store, Stamp* stamp) {
    if (!is_file(store.assets / kConverted) || !read_stamp(store, stamp) ||
        stamp->identity != store.expected_sha1 ||
        outdated(store, stamp->prepared))
        return false;
    return !is_file(store.rom_file) ||
           header_hash(store.rom_file) == stamp->source_header;
}

void remove_converted(const NdsRomStore& store) {
    std::error_code ec;
    fs::remove(store.assets / kStamp, ec);
    fs::remove(store.assets / kConverted, ec);
}

std::vector<fs::path> folders(const NdsRomStore& store) {
    std::vector<fs::path> found;
    std::error_code ec;
    for (const fs::directory_entry& entry :
         fs::directory_iterator(store.assets, ec))
        if (entry.is_directory(ec)) found.push_back(entry.path());
    std::sort(found.begin(), found.end());
    return found;
}

// What an interrupted unpacking or conversion left, this version's or not.
bool temporary(const fs::path& dir) {
    const std::string suffix = dir.extension().string();
    return dir.filename() == kWork || suffix == ".partial" ||
           suffix == ".unpacked" || suffix == ".converted" ||
           suffix == ".prepared";
}

// A folder an earlier version of the program would run.
bool runnable(const NdsRomStore& store, const fs::path& dir,
              NdsRomFolderInfo* info) {
    std::error_code ec;
    if (!store.use_folders ||
        (!store.folder.empty() && !fs::equivalent(dir, store.folder, ec)))
        return false;
#if !defined(__SWITCH__)  // no such program there: a copy from a computer
    if (is_file(dir / kNdsContentOwner)) return false;
#endif
    return !temporary(dir) && nds_rom_folder_is(dir) &&
           nds_rom_folder_info(dir, info, nullptr) &&
           (info->sha1 == store.expected_sha1 ||
            info->identity == store.expected_sha1);
}

void keep(const fs::path& dir, const std::string& reason) {
    std::fprintf(stderr, "[rom] keeping %s: %s\n", dir.string().c_str(),
                 reason.c_str());
    std::ofstream(dir / kKeep)
        << "This folder was not replaced by a single ROM file: " << reason
        << ".\nDelete this text file to have the game try again.\n";
}

// Converts `rom` into assets/converted.nds.
bool convert(const NdsRomStore& store, const std::vector<uint8_t>& rom,
             const std::string& rom_sha1, const Span& span,
             std::string* sha1, std::string* error) {
    std::error_code ec;
    const fs::path work = store.assets / kWork;
    struct Cleanup {
        fs::path dir;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{work};
    fs::remove_all(work, ec);
    fs::create_directories(work, ec);
    std::fprintf(stderr, "[rom] converting %s\n", rom_sha1.c_str());
    span.part(0, 0.3).start();
    if (!nds_rom_folder_unpack(rom, work / "source", error)) return false;
    span.part(0.3, 0.8).start();
    if (!store.convert(rom_sha1, work / "source", work / "new", error))
        return false;
    fs::remove_all(work / "source", ec);
    span.part(0.8, 0.9).start();
    NdsRomFolderInfo info;
    std::vector<uint8_t> image;
    if (!nds_rom_folder_info(work / "new", &info, error) ||
        !nds_rom_folder_pack(work / "new", &image, error))
        return false;
    fs::remove_all(work, ec);
    remove_converted(store);  // the stamp is written last: it vouches for it
    if (!write_image(store.assets / kConverted, image, span.part(0.9, 1))) {
        *error = "cannot write " + (store.assets / kConverted).string();
        return false;
    }
    *sha1 = hash(image);
    std::ofstream stamp(store.assets / kStamp);
    stamp << hash(std::vector<uint8_t>(rom.begin(), rom.begin() + 0x200))
          << "\n" << *sha1 << "\n" << info.identity << "\n" << info.prepared
          << "\n";
    stamp.close();
    if (stamp) return true;
    remove_converted(store);
    *error = "cannot write " + (store.assets / kStamp).string();
    return false;
}

// Takes one unpacked folder over. It is deleted only when a file that was read
// back holds everything it did; otherwise keep.txt says why it stays.
void take_over(const NdsRomStore& store, const fs::path& dir,
               const NdsRomFolderInfo& info, const Span& span) {
    std::error_code ec;
    std::string error;
    std::vector<uint8_t> bytes, packed;
    span.part(0, 0.05).start();
    const bool have_rom = is_file(store.rom_file) &&
                          read_rom(store.rom_file, &bytes) &&
                          hash(bytes) == info.sha1;
    if (!have_rom && fs::exists(store.rom_file, ec))
        return keep(dir, store.rom_file.filename().string() +
                             " is another ROM");

    if (info.sha1 == store.expected_sha1) {
        bytes.clear();
        span.part(0.05, 0.6).start();
        if (!nds_rom_folder_pack(dir, &packed, &error))
            return keep(dir, error);
        if (hash(packed) != info.sha1)
            return keep(dir, "its files were changed");
        if (!have_rom &&
            !write_image(store.rom_file, packed, span.part(0.6, 0.8)))
            return keep(dir, "cannot write " + store.rom_file.string());
    } else {
        if (!have_rom) {
            if (!read_rom(dir / kOriginal, &bytes) ||
                hash(bytes) != info.sha1)
                return keep(dir, "the ROM it was made from is not there");
            fs::rename(dir / kOriginal, store.rom_file, ec);
            if (ec)
                return keep(dir, "cannot create " + store.rom_file.string());
        }
        std::string sha1;
        if (!store.convertible(info.sha1))
            return keep(dir, "this version cannot convert its ROM");
        if (!convert(store, bytes, info.sha1, span.part(0.05, 0.7), &sha1,
                     &error))
            return keep(dir, error);
        bytes = {};
        // Nothing can run data prepared by another version, changed or not:
        // converting it again always replaced the folder.
        if (!outdated(store, info.prepared)) {
            span.part(0.7, 0.8).start();
            const bool read = nds_rom_folder_pack(dir, &packed, &error);
            if (!read || hash(packed) != sha1) {
                remove_converted(store);
                return keep(dir, read ? "its files were changed" : error);
            }
        }
    }
    std::fprintf(stderr, "[rom] removing %s, now one file\n",
                 dir.string().c_str());
    span.part(0.8, 1).start();
    nds_rom_folder_remove(dir);
}

}  // namespace

fs::path nds_rom_store_file(const NdsRomStore& store) {
    NdsRomFolderInfo info;
    for (const fs::path& dir : folders(store))
        if (runnable(store, dir, &info)) return dir;
    Stamp stamp;
    return converted_usable(store, &stamp) ? store.assets / kConverted
                                           : store.rom_file;
}

NdsRomStoreResult nds_rom_store_load(const NdsRomStore& store,
                                     NdsStoredRom* out) {
    *out = {};
    const std::vector<fs::path> found = folders(store);
    for (const fs::path& dir : found) {
        NdsRomFolderInfo info;
        if (temporary(dir) || nds_rom_folder_half_removed(dir) ||
            (runnable(store, dir, &info) && !is_file(dir / kKeep)))
            return NdsRomStoreResult::NeedsWork;
    }
    for (const fs::path& dir : found) {
        NdsRomFolderInfo info;
        std::string error;
        if (!runnable(store, dir, &info) || outdated(store, info.prepared))
            continue;
        if (!nds_rom_folder_pack(dir, &out->bytes, &error)) {
            std::fprintf(stderr, "[rom] %s\n", error.c_str());
            continue;
        }
        out->sha1 = hash(out->bytes);
        if (info.identity.empty() && out->sha1 != store.expected_sha1) {
            // Its code may be changed too, and nothing says it still runs.
            std::fprintf(stderr, "[rom] %s was changed and its rom.toml has "
                                 "no identity: not used\n",
                         dir.string().c_str());
            continue;
        }
        out->path = dir;
        out->identity = info.identity;
        return NdsRomStoreResult::Ready;
    }

    Stamp stamp;
    if (converted_usable(store, &stamp)) {
        out->path = store.assets / kConverted;
        if (read_image(out->path, &out->bytes)) {
            out->sha1 = hash(out->bytes);
            out->identity = stamp.identity;
            if (out->sha1 == stamp.sha1) return NdsRomStoreResult::Ready;
        }
        std::fprintf(stderr, "[rom] %s is damaged\n",
                     out->path.string().c_str());
    }

    *out = {};
    if (!is_file(store.rom_file)) return NdsRomStoreResult::Missing;
    out->path = store.rom_file;
    if (!read_rom(store.rom_file, &out->bytes))
        return NdsRomStoreResult::Unreadable;
    out->sha1 = hash(out->bytes);
    if (out->sha1 == store.expected_sha1) return NdsRomStoreResult::Ready;
    return store.convertible(out->sha1) ? NdsRomStoreResult::NeedsWork
                                        : NdsRomStoreResult::NotThisGame;
}

fs::path nds_rom_store_adopt(const NdsRomStore& store, const fs::path& rom,
                             const fs::path& dest, bool move) {
    std::error_code ec;
    fs::create_directories(store.assets, ec);
    const ProcessLock lock(store.assets / ".lock");
    fs::path path = dest;
    for (int n = 2; fs::exists(path, ec); ++n) {
        if (same_file(rom, path)) {
            if (move && !fs::equivalent(rom, path, ec)) fs::remove(rom, ec);
            return path;
        }
        path = dest.parent_path() / (dest.stem().string() + "-" +
                                     std::to_string(n) +
                                     dest.extension().string());
    }
    if (move) {
        fs::rename(rom, path, ec);
    } else {
        fs::path partial = path;
        partial += ".partial";
        fs::copy_file(rom, partial, fs::copy_options::overwrite_existing, ec);
        if (!ec) fs::rename(partial, path, ec);
        if (ec) {
            std::error_code ignored;
            fs::remove(partial, ignored);
        }
    }
    if (!ec) return path;
    std::fprintf(stderr, "[rom] cannot put %s at %s: %s\n",
                 rom.string().c_str(), path.string().c_str(),
                 ec.message().c_str());
    return rom;
}

NdsRomStoreResult nds_rom_store_prepare(const NdsRomStore& store,
                                        NdsStoredRom* out,
                                        std::string* error) {
    std::error_code ec;
    fs::create_directories(store.assets, ec);
    const ProcessLock lock(store.assets / ".lock");
    if (lock.waited()) *out = {};
    // With the ROM's bytes, the load found no folder to take over.
    if (out->bytes.empty()) {
        const std::vector<fs::path> found = folders(store);
        for (size_t i = 0; i < found.size(); ++i) {
            const fs::path& dir = found[i];
            const Span span =
                kPreparing.part(double(i) / double(found.size()),
                                double(i + 1) / double(found.size()));
            span.start();
            NdsRomFolderInfo info;
            if (temporary(dir)) fs::remove_all(dir, ec);
            else if (nds_rom_folder_half_removed(dir))
                nds_rom_folder_remove(dir);
            else if (runnable(store, dir, &info) && !is_file(dir / kKeep))
                take_over(store, dir, info, span);
        }
        kLoading.start();
        const NdsRomStoreResult result = nds_rom_store_load(store, out);
        if (result != NdsRomStoreResult::NeedsWork) return result;
        if (out->bytes.empty()) {
            *error = "cannot write to " + store.assets.string();
            return NdsRomStoreResult::Failed;
        }
    }
    const std::vector<uint8_t> rom = std::move(out->bytes);
    std::string sha1;
    if (!convert(store, rom, out->sha1, kPreparing, &sha1, error))
        return NdsRomStoreResult::Failed;
    kLoading.start();
    const NdsRomStoreResult result = nds_rom_store_load(store, out);
    if (result != NdsRomStoreResult::NeedsWork) return result;
    *error = "cannot read " + (store.assets / kConverted).string();
    return NdsRomStoreResult::Failed;
}
