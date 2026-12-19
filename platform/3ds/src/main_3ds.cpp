// SPDX-License-Identifier: GPL-3.0-or-later
// 3DS entry: point the game at its folders on the SD card, then run its main().
//   sdmc:/3ds/d2d/        settings, saves, d2d.log
//   sdmc:/3ds/d2d/data/   your Diablo II MPQs
#include <log.hpp>
#include <3ds.h>

#include <csignal>
#include <cstdio>
#include <exception>
#include <fstream>
#include <string>
#include <vector>
#include <cstdlib>
#include <sys/stat.h>
#include <algorithm>
#include <cctype>
#include <dirent.h>

int d2d_main(int argc, char** argv);
void logs_3ds_start();
void logs_3ds_exit();
extern "C" void __appExit(void);   // libctru (system/appExit.c): the services' exits
extern "C" void (*__system_retAddr)(void);   // libctru: what its exit calls last (set by aptExit)
[[noreturn]] void d2d_3ds_leave();

// The game is far bigger than libctru's defaults allow for.
extern "C" {
// The main thread: 2 MiB. Upstream main() and load_scene take ~1.1 MB of stack (their Android note); at 1 MiB
// the merged build overflowed at boot (an undefined instruction at PC 0, SP past the stack).
u32 __stacksize__ = 2 * 1024 * 1024;
// libctru would set 32 MiB aside as linear (physically contiguous) memory.
// Only sound buffers and the GPU need that; the game's heap needs the rest.
u32 __ctru_linear_heap_size = 8 * 1024 * 1024;

// The heaps, in place of libctru's: all the process may commit, less the
// linear heap above, goes to the ordinary heap, but no more than its
// address range holds (96 MiB). In the New 3DS's 124 MiB mode libctru's own
// sum asks for more than that and the console stops before main(); what
// doesn't fit becomes linear memory instead.
extern char* fake_heap_start;
extern char* fake_heap_end;
extern u32 __ctru_heap;
extern u32 __ctru_heap_size;
extern u32 __ctru_linear_heap;
void mappableInit(u32 addrMin, u32 addrMax);

void __system_allocateHeaps(void) {
    Handle limit = 0;
    if (R_FAILED(svcGetResourceLimit(&limit, CUR_PROCESS_HANDLE))) svcBreak(USERBREAK_PANIC);
    s64 most = 0, now = 0;
    ResourceLimitType type = RESLIMIT_COMMIT;
    svcGetResourceLimitLimitValues(&most, limit, &type, 1);
    svcGetResourceLimitCurrentValues(&now, limit, &type, 1);
    svcCloseHandle(limit);
    const u32 remaining = u32(most - now) & ~0xFFFu;
    const u32 area = OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN;
    u32 heap = remaining > __ctru_linear_heap_size ? remaining - __ctru_linear_heap_size : 0;
    if (heap > area) heap = area;
    __ctru_heap_size = heap;
    __ctru_linear_heap_size = remaining - heap;
    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0, __ctru_heap_size, MEMOP_ALLOC, MemPerm(MEMPERM_READ | MEMPERM_WRITE)))) svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MemPerm(MEMPERM_READ | MEMPERM_WRITE)))) svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = reinterpret_cast<char*>(__ctru_heap);
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
}

// A failed assert, an abort or an uncaught exception ends a 3DS program
// without a word. Say what it was in the log first.
namespace d2d::log { void write_pending(); }

namespace {
void last_words(const char* what, const char* detail = "") {
    d2d::log::write_pending();   // what the background writer still holds, first
    if (std::FILE* out = std::fopen("sdmc:/3ds/d2d/d2d.log", "a")) {
        std::fprintf(out, "[FATAL] %s%s%s\n", what, *detail ? ": " : "", detail);
        std::fclose(out);
    }
}
}  // namespace

extern "C" void __assert_func(const char* file, int line, const char* function, const char* expression) {
    char text[384];
    std::snprintf(text, sizeof text, "%s (%s:%d, %s)", expression ? expression : "?", file ? file : "?", line, function ? function : "?");
    last_words("assertion failed", text);
    std::abort();
}

int main(int, char**) {
    std::signal(SIGABRT, [](int) { last_words("abort()"); });
    std::set_terminate([] {
        try { if (const auto error = std::current_exception()) std::rethrow_exception(error); last_words("terminate() with no exception"); }
        catch (const std::exception& error) { last_words("uncaught exception", error.what()); }
        catch (...) { last_words("uncaught exception of unknown type"); }
        std::_Exit(1);
    });
    osSetSpeedupEnable(true);   // New 3DS: 804 MHz and the L2 cache
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/d2d", 0777);
    mkdir("sdmc:/3ds/d2d/data", 0777);
    // What this start was given, kept across runs (the game's own log starts later and rotates).
    const char* const flag = "sdmc:/3ds/d2d/relaunch.flag";
    const bool short_of_memory = envGetHeapSize() < 88u * 1024 * 1024;
    struct stat seen{};
    const bool retried = stat(flag, &seen) == 0;
    if (std::FILE* out = std::fopen("sdmc:/3ds/d2d/boot.log", "a")) {
        std::fprintf(out, "start: application memory %lu MiB (type %u), heap %lu MiB, linear %lu MiB%s%s\n", static_cast<unsigned long>(osGetMemRegionSize(MEMREGION_APPLICATION) >> 20),
                     unsigned(*reinterpret_cast<const u8*>(0x1FF80030)), static_cast<unsigned long>(envGetHeapSize() >> 20), static_cast<unsigned long>(envGetLinearHeapSize() >> 20),
                     short_of_memory ? " -- too little" : "", short_of_memory && !retried ? ", starting again" : "");
        std::fclose(out);
    }
    // Too little memory: the console started us in its 64 MiB mode (seen on a first start from the
    // HOME menu; the second got the 124 MiB mode). Start ourselves again once; if that doesn't
    // help either, say so instead of crashing in a level build.
    if (short_of_memory && !retried) {
        if (std::FILE* out = std::fopen(flag, "w")) std::fclose(out);
        aptSetChainloaderToSelf();
        return 0;
    }
    std::remove(flag);
    if (short_of_memory) {
        gfxInitDefault();
        consoleInit(GFX_BOTTOM, nullptr);
        std::printf("\n d2d needs the New 3DS's extended\n memory mode and got %lu MiB.\n\n Install the .cia and start it from\n the HOME menu (not from FBI or the\n Homebrew Launcher).\n\n START to exit.\n", static_cast<unsigned long>(envGetHeapSize() >> 20));
        while (aptMainLoop()) { hidScanInput(); if (hidKeysDown() & KEY_START) break; gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank(); }
        gfxExit();
        return 0;
    }
    // The player's own game files: without them say which, on the screen, instead of an engine error. By the
    // folder's listing, any case: an emulator's SD card is a case-sensitive host folder (D2Exp.mpq).
    {
        static constexpr const char* kNeeded[] = { "d2data.mpq", "d2char.mpq", "d2sfx.mpq", "d2speech.mpq", "d2exp.mpq", "d2xtalk.mpq" };   // (LODPatch_114d.exe only for files older than 1.14d)
        std::vector<std::string> present;
        if (DIR* dir = opendir("sdmc:/3ds/d2d/data")) {
            while (const dirent* entry = readdir(dir)) {
                std::string name = entry->d_name;
                for (auto& letter : name) letter = char(std::tolower(static_cast<unsigned char>(letter)));
                present.push_back(std::move(name));
            }
            closedir(dir);
        }
        std::string missing;
        for (const char* name : kNeeded)
            if (std::find(present.begin(), present.end(), name) == present.end()) {
                std::string upper = name;
                for (auto& letter : upper) letter = char(std::toupper(static_cast<unsigned char>(letter)));
                missing += "   " + upper + "\n";
            }
        if (!missing.empty()) {
            gfxInitDefault();
            consoleInit(GFX_BOTTOM, nullptr);
            std::printf("\n Sanctuary Pocket needs your own\n Diablo II + Lord of Destruction files\n in /3ds/d2d/data/ on the SD card.\n\n Missing:\n%s\n See platform/3ds/README.md on\n github.com/ratherDashing/d2decomped\n\n START to exit.\n", missing.c_str());
            while (aptMainLoop()) { hidScanInput(); if (hidKeysDown() & KEY_START) break; gfxFlushBuffers(); gfxSwapBuffers(); gspWaitForVBlank(); }
            gfxExit();
            return 0;
        }
    }
    logs_3ds_start();            // the earlier runs' logs kept (and uploaded when a server is named: logs_3ds.cpp)
    setenv("D2D_USER_DIR", "sdmc:/3ds/d2d", 1);
    setenv("D2_MPQ_DIR", "sdmc:/3ds/d2d/data", 1);
    setenv("HOME", "sdmc:/3ds/d2d", 1);
    setenv("D2D_HANDHELD", "1", 1);   // the 400x240 world view and the second screen's HUD
    setenv("D2_PATCH_INSTALLER", "sdmc:/3ds/d2d/data/LODPatch_114d.exe", 0);
    // The game's arguments: --no-video, then any in sdmc:/3ds/d2d/args.txt (one a line; for testing,
    // e.g. --start-screen ingame).
    static std::vector<std::string> words{ "d2d", "--no-video" };
    if (std::ifstream file("sdmc:/3ds/d2d/args.txt"); file)
        for (std::string line; std::getline(file, line);) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) words.push_back(line);
        }
    static std::vector<char*> args;
    for (auto& text : words) args.push_back(text.data());
    args.push_back(nullptr);
    const int result = d2d_main(int(words.size()), args.data());
    logs_3ds_exit();
    // Ended here, not by returning: the area builder, the animation and sound workers may still be
    // reading, and libctru's exit frees the heap under them (a data abort on closing from HOME while
    // loading). The services are closed as libctru's exit would (__appExit: APT tells HOME we are done),
    // then the kernel takes the threads and the memory down together; files are flushed first.
    // aptExit leaves its last step for libctru's exit to take (__system_retAddr = APT_CloseApplication,
    // which tells HOME we're gone and ends the process): without it HOME waits on a half-closed program
    // and the console asks to be restarted (seen leaving by Save and Exit).
    (void)result;
    d2d_3ds_leave();
}

// The way out, from main() above and from the loading screen (closed from HOME with the loader still going).
[[noreturn]] void d2d_3ds_leave() {
    std::fflush(nullptr);
    __appExit();
    if (__system_retAddr) __system_retAddr();
    svcExitProcess();
}

// newlib declares these and devkitARM has no users: the game's home-folder
// lookups fall back to $HOME, set above.
#include <pwd.h>
#include <unistd.h>
extern "C" {
uid_t getuid(void) { return 0; }
struct passwd* getpwuid(uid_t) { return nullptr; }
}
