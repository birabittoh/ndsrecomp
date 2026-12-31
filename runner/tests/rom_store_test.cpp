// rom_store.h with a synthetic ROM and a made-up conversion: which file runs,
// and that an unpacked folder is only deleted once a file replaces it.

#include "rom_store.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <thread>

#include "progress.h"
#include "rom_folder.h"
#include "sha1.h"

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
using Result = NdsRomStoreResult;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

void put32(Bytes& d, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) d[at + i] = static_cast<uint8_t>(v >> (8 * i));
}

Bytes read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void write(const fs::path& path, const Bytes& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
}

std::string sha(const Bytes& d) { return gba::sha1(d.data(), d.size()).hex(); }

// 128 KiB, one file (unnamed/0000.bin), padded with 0xFF.
Bytes make_rom(const char* code) {
    Bytes rom(0x20000, 0xFF);
    std::fill(rom.begin(), rom.begin() + 0x4000, 0);
    std::memcpy(&rom[0x0C], code, 4);
    put32(rom, 0x20, 0x4000); put32(rom, 0x2C, 0x100);
    put32(rom, 0x30, 0x4200); put32(rom, 0x3C, 0x100);
    put32(rom, 0x48, 0x4600); put32(rom, 0x4C, 8);
    put32(rom, 0x4600, 0x5000); put32(rom, 0x4604, 0x5010);
    for (int i = 0; i < 0x10; ++i) rom[0x5000 + i] = code[3];
    put32(rom, 0x80, 0x5010);
    put32(rom, 0x84, 0x4000);
    return rom;
}

const Bytes kEurope = make_rom("TSTP"), kJapan = make_rom("TSTJ"),
            kOther = make_rom("NOPE");
std::string g_version = "v1";
int g_conversions = 0;

// The source with another ARM7, named as kEurope's code.
bool fake_convert(const std::string&, const fs::path& source,
                  const fs::path& dest, std::string*) {
    ++g_conversions;
    fs::copy(source, dest, fs::copy_options::recursive);
    write(dest / "arm7.bin", Bytes(0x100, 0x77));
    const Bytes old = read(source / "rom.toml");
    std::string text(old.begin(), old.end());
    text.replace(text.find("size = "), 0,
                 "identity = \"" + sha(kEurope) + "\"\nprepared = \"" +
                     g_version + "\"\n");
    write(dest / "rom.toml", Bytes(text.begin(), text.end()));
    return true;
}

fs::path g_root;

NdsRomStore fresh() {
    std::error_code ec;
    fs::remove_all(g_root, ec);
    fs::create_directories(g_root / "assets");
    g_version = "v1";
    g_conversions = 0;
    NdsRomStore store;
    store.rom_file = g_root / "game.nds";
    store.assets = g_root / "assets";
    store.expected_sha1 = sha(kEurope);
    store.prepared_version = g_version;
    store.convertible = [](const std::string& sha1) {
        return sha1 == sha(kJapan);
    };
    store.convert = fake_convert;
    return store;
}

// What a start does.
Result start(const NdsRomStore& store, NdsStoredRom* rom) {
    std::string error;
    Result result = nds_rom_store_load(store, rom);
    if (result == Result::NeedsWork) {
        nds_progress_reset();
        std::atomic<bool> done{false}, back{false};
        std::thread watch([&] {
            for (double last = 0; !done.load();) {
                const double now = nds_progress_value();
                if (now < last) back = true;
                last = now;
            }
        });
        result = nds_rom_store_prepare(store, rom, &error);
        done = true;
        watch.join();
        check(!back, "the bar never goes back");
        check(result != Result::Ready || nds_progress_value() > 0.95,
              "and ends full");
    }
    return result;
}

// An earlier version's converted folder.
void old_converted(const NdsRomStore& store, bool original) {
    std::string error;
    const fs::path source = g_root / "source", dir = store.assets / "japan";
    check(nds_rom_folder_unpack(kJapan, source, &error), "unpack japan");
    fake_convert("", source, dir, &error);
    fs::remove_all(source);
    if (original) write(dir / "original.nds", kJapan);
    g_conversions = 0;
}

void test_files() {
    NdsStoredRom rom;
    NdsRomStore store = fresh();
    check(start(store, &rom) == Result::Missing, "no ROM");
    write(store.rom_file, kOther);
    check(start(store, &rom) == Result::NotThisGame, "another game");

    write(store.rom_file, kEurope);
    check(nds_rom_store_load(store, &rom) == Result::Ready &&
              rom.bytes == kEurope && rom.sha1 == sha(kEurope) &&
              rom.identity.empty(),
          "the build's release runs from its file");
    check(fs::is_empty(store.assets), "and writes nothing");
    write(store.rom_file, Bytes(kEurope.begin(), kEurope.begin() + 0x5010));
    check(start(store, &rom) == Result::Ready && rom.bytes == kEurope,
          "trimmed ROM");

    write(store.rom_file, kJapan);
    check(nds_rom_store_load(store, &rom) == Result::NeedsWork,
          "another release needs converting");
    check(start(store, &rom) == Result::Ready && g_conversions == 1 &&
              rom.identity == sha(kEurope) && rom.sha1 == sha(rom.bytes) &&
              rom.bytes[0x4200] == 0x77,
          "converted");
    check(!fs::exists(store.assets / "converting"), "no work folder left");
    check(nds_rom_store_load(store, &rom) == Result::Ready &&
              nds_rom_store_file(store) == store.assets / "converted.nds",
          "then runs from the converted file");
    check(read(store.rom_file) == kJapan, "the player's ROM is untouched");

    Bytes damaged = read(store.assets / "converted.nds");
    damaged[0x5000] ^= 1;
    write(store.assets / "converted.nds", damaged);
    check(start(store, &rom) == Result::Ready && g_conversions == 2,
          "a damaged one is converted again");

    store.prepared_version = g_version = "v2";
    check(start(store, &rom) == Result::Ready && g_conversions == 3,
          "another version's is converted again");
    fs::remove(store.rom_file);
    check(start(store, &rom) == Result::Ready && g_conversions == 3,
          "runs without the player's ROM");
    store.prepared_version = g_version = "v3";
    check(start(store, &rom) == Result::Missing, "until a new version needs it");

    store = fresh();
    write(store.rom_file, kJapan);
    start(store, &rom);
    write(store.rom_file, kEurope);
    check(start(store, &rom) == Result::Ready && rom.bytes == kEurope,
          "a ROM put in its place is the one that runs");
}

void test_unpacked_folder() {
    NdsStoredRom rom;
    std::string error;
    for (const bool have_rom : {false, true}) {
        const NdsRomStore store = fresh();
        const fs::path dir = store.assets / "europe";
        nds_rom_folder_unpack(kEurope, dir, &error);
        write(dir / "image.nds", kEurope);
        if (have_rom) write(store.rom_file, kEurope);
        check(nds_rom_store_file(store) == dir, "the folder has the picture");
        check(start(store, &rom) == Result::Ready && rom.bytes == kEurope,
              "an unpacked folder is taken over");
        check(read(store.rom_file) == kEurope && !fs::exists(dir),
              "its ROM is a file and the folder gone");
    }

    NdsRomStore store = fresh();
    const fs::path dir = store.assets / "europe";
    nds_rom_folder_unpack(kEurope, dir, &error);
    write(dir / "notes.md", Bytes(3, 'x'));
    check(start(store, &rom) == Result::Ready &&
              fs::exists(dir / "notes.md") && !fs::exists(dir / "arm9.bin"),
          "a file that is not the ROM's stays");
    check(nds_rom_store_load(store, &rom) == Result::Ready, "and is ignored");

    store = fresh();
    nds_rom_folder_unpack(kEurope, dir, &error);
    write(dir / "unnamed/0000.bin", Bytes(0x10, 0xAB));
    check(start(store, &rom) == Result::Missing && fs::exists(dir / "arm9.bin"),
          "a changed folder that never ran stays, unused");
    write(store.rom_file, kEurope);
    check(start(store, &rom) == Result::Ready && rom.bytes == kEurope &&
              fs::exists(dir / "arm9.bin"),
          "beside the ROM too");

    store = fresh();
    nds_rom_folder_unpack(kEurope, dir, &error);
    write(store.rom_file, kOther);
    check(start(store, &rom) == Result::Ready && rom.bytes == kEurope &&
              read(store.rom_file) == kOther && fs::exists(dir / "arm9.bin"),
          "another ROM in the way is not overwritten");

    store = fresh();
    nds_rom_folder_unpack(kEurope, dir, &error);
    fs::rename(dir / "rom.toml", dir / "rom.toml.old");
    fs::remove(dir / "arm9.bin");
    write(store.rom_file, kEurope);
    check(start(store, &rom) == Result::Ready && !fs::exists(dir),
          "an interrupted removal is finished");
}

void test_which_folder() {
    NdsStoredRom rom;
    std::string error;
    const auto setup = [&] {
        NdsRomStore store = fresh();
        old_converted(store, true);
        nds_rom_folder_unpack(kEurope, store.assets / "europe", &error);
        return store;
    };
    NdsRomStore store = setup();
    const fs::path europe = store.assets / "europe",
                   japan = store.assets / "japan";
    store.folder = europe;
    check(start(store, &rom) == Result::Ready && rom.bytes == kEurope &&
              !fs::exists(europe) && read(store.rom_file) == kEurope,
          "the folder the settings name is taken over");
    check(fs::exists(japan / "original.nds") && g_conversions == 0,
          "and another release's left alone");

    store = setup();
    store.folder = japan;
    check(start(store, &rom) == Result::Ready && rom.bytes[0x4200] == 0x77 &&
              !fs::exists(japan) && fs::exists(europe / "arm9.bin"),
          "the same with a converted one");

    store = setup();
    store.use_folders = false;
    write(store.rom_file, kEurope);
    check(nds_rom_store_load(store, &rom) == Result::Ready &&
              rom.path == store.rom_file && fs::exists(europe / "arm9.bin") &&
              fs::exists(japan / "arm9.bin"),
          "a ROM file the player names runs, whatever is unpacked");

    store = fresh();
    nds_rom_folder_unpack(kEurope, europe, &error);
    write(europe / kNdsContentOwner, Bytes(3, 'x'));
    check(start(store, &rom) == Result::Missing &&
              fs::exists(europe / "arm9.bin"),
          "a launcher's folder is not ours to take over");

    store = fresh();
    write(store.rom_file, Bytes(10, 0));
    check(start(store, &rom) == Result::Unreadable, "not a ROM at all");
}

void test_adopt() {
    const NdsRomStore store = fresh();
    const fs::path picked = g_root / "downloads" / "my rom.nds",
                   dest = store.rom_file, second = g_root / "game-2.nds";
    fs::create_directories(picked.parent_path());
    write(picked, kEurope);
    check(nds_rom_store_adopt(store, picked, dest, false) == dest &&
              read(dest) == kEurope && read(picked) == kEurope,
          "a picked ROM is copied");
    check(nds_rom_store_adopt(store, picked, dest, false) == dest &&
              !fs::exists(second),
          "once");
    check(nds_rom_store_adopt(store, dest, dest, false) == dest &&
              nds_rom_store_adopt(store, dest, dest, true) == dest &&
              read(dest) == kEurope,
          "the copy itself stays where it is");
    write(picked, kJapan);
    for (int i = 0; i < 2; ++i)
        check(nds_rom_store_adopt(store, picked, dest, false) == second &&
                  read(dest) == kEurope && read(second) == kJapan &&
                  !fs::exists(g_root / "game-3.nds"),
              "another ROM goes beside it");
    check(nds_rom_store_adopt(store, picked, dest, true) == second &&
              !fs::exists(picked),
          "a temporary copy of one already there goes");
    write(picked, kOther);
    check(nds_rom_store_adopt(store, picked, dest, true) ==
                  g_root / "game-3.nds" && !fs::exists(picked),
          "or is moved");
    write(picked, kEurope);
    const fs::path nowhere = g_root / "missing" / "game.nds";
    check(nds_rom_store_adopt(store, picked, nowhere, false) == picked &&
              read(picked) == kEurope,
          "a failed copy leaves the picked file in use");
}

void test_two_at_once() {
    const NdsRomStore store = fresh();
    old_converted(store, true);
    NdsStoredRom roms[4];
    Result results[4];
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i)
        threads.emplace_back([&, i] {
            std::string error;
            results[i] = nds_rom_store_load(store, &roms[i]);
            if (results[i] == Result::NeedsWork)
                results[i] = nds_rom_store_prepare(store, &roms[i], &error);
        });
    for (std::thread& thread : threads) thread.join();
    for (int i = 0; i < 4; ++i)
        check(results[i] == Result::Ready && roms[i].bytes == roms[0].bytes &&
                  !roms[i].bytes.empty(),
              "instances started together all run");
    check(g_conversions == 1 && read(store.rom_file) == kJapan &&
              !fs::exists(store.assets / "japan"),
          "and one of them does the work");
}

void test_converted_folder() {
    NdsStoredRom rom;
    for (const bool have_rom : {false, true}) {
        const NdsRomStore store = fresh();
        old_converted(store, true);
        if (have_rom) write(store.rom_file, kJapan);
        check(start(store, &rom) == Result::Ready && g_conversions == 1 &&
                  rom.bytes[0x4200] == 0x77 && rom.identity == sha(kEurope),
              "a converted folder is taken over");
        check(read(store.rom_file) == kJapan &&
                  !fs::exists(store.assets / "japan"),
              "its original is the file and the folder gone");
        check(nds_rom_store_load(store, &rom) == Result::Ready &&
                  g_conversions == 1, "once");
    }

    NdsRomStore store = fresh();
    const fs::path dir = store.assets / "japan";
    old_converted(store, true);
    write(dir / "unnamed/0000.bin", Bytes(0x10, 0xAB));
    check(start(store, &rom) == Result::Ready && rom.bytes[0x5000] == 0xAB &&
              fs::exists(dir / "arm9.bin") &&
              !fs::exists(store.assets / "converted.nds"),
          "a changed converted folder still runs");
    check(nds_rom_store_load(store, &rom) == Result::Ready &&
              rom.bytes[0x5000] == 0xAB && g_conversions == 1,
          "without converting each time");
    check(read(store.rom_file) == kJapan, "its original is not lost");

    store = fresh();
    old_converted(store, false);
    check(start(store, &rom) == Result::Ready && rom.path == dir &&
              g_conversions == 0,
          "a converted folder without its original still runs");

    store = fresh();
    old_converted(store, true);
    store.prepared_version = g_version = "v2";
    check(start(store, &rom) == Result::Ready && g_conversions == 1 &&
              !fs::exists(dir) && read(store.rom_file) == kJapan,
          "an outdated folder is converted again from its original");
}

}  // namespace

int main() {
    g_root = fs::temp_directory_path() / "ndsrecomp_rom_store_test";
    test_files();
    test_unpacked_folder();
    test_converted_folder();
    test_which_folder();
    test_adopt();
    test_two_at_once();
    std::error_code ec;
    fs::remove_all(g_root, ec);
    if (failures == 0) std::puts("rom_store_test: ok");
    return failures ? 1 : 0;
}
