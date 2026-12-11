// PS Vita startup. A LiveArea app gets no command line and no environment, so this
// builds both from ux0:data/gt4vita/ before main() parses them:
//   log.txt      everything the runner prints, rewritten at every launch
//   options.txt  KEY=VALUE lines become environment variables (the PS2_* switches);
//                lines starting with "-" are runner arguments (for example --press 300:start)
//   gt4.iso      the owner's disc image (GT4_ISO=<path> in options.txt to use another);
//                on a FAT32 card it is split into gt4.iso.0, gt4.iso.1, ... (under 4 GB each)
//   core.elf     made from the disc's CORE.GT4 at the first launch
//   card.ps2     memory card

#include "vita.hpp"
#include "stability.hpp"

#include "ps2/memory.hpp"
#include "ps2/platform.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>
#include <kubridge.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

// Read at startup by newlib (heap) and by vita-elf-create (main thread stack). The code and
// static data take about 86 MB; this keeps the total near 215 MB, under the app budget.
extern "C" {
int _newlib_heap_size_user = 128 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

// vitaGL (built with LOG_ERRORS=1, tools/build_vitagl.sh) reports GL errors and failed
// allocations through sceClibPrintf, which only a debug console sees. This definition takes
// the place of the system stub, so the first 300 messages go to log.txt instead. Formatted
// by the system's own sceClibVsnprintf: newlib lacks some of the length modifiers vitaGL uses.
int sceClibPrintf(const char *format, ...) {
    static int count = 0;
    if (count >= 300) return 0;
    char text[512];
    va_list args;
    va_start(args, format);
    const int n = sceClibVsnprintf(text, sizeof text, format, args);
    va_end(args);
    std::fprintf(stderr, "[vitaGL] %s%s", text, ++count == 300 ? "[vitaGL] (no more messages)\n" : "");
    return n;
}
}

namespace {

const std::string kDir = "ux0:data/gt4vita";

// Written when options.txt is missing.
const char kDefaultOptions[] =
    "# GT4Vita options. KEY=VALUE sets a switch, lines starting with - are runner arguments\n"
    "# (for example --press 5000:cross). Delete this file to get the defaults back.\n"
    "\n"
    "# Emulation, VU1 and graphics run on the Vita's three cores. PS2_ONE_THREAD=1 puts them\n"
    "# all on one (slower; the mode before 00.05).\n"
    "# PS2_ONE_THREAD=1\n"
    "# GPU renderer (vitaGL; needs ur0:data/libshacccg.suprx). PS2_GS=cpu is the software\n"
    "# rasterizer (add PS2_DRAW_EVERY=60 to draw one frame per emulated second);\n"
    "# PS2_GS=none draws nothing (fastest, black screen).\n"
    "PS2_GS=hw\n"
    "# PS2_MUTE=1 turns the sound off (the game runs the same).\n"
    "# GT4_ISO=ux0:data/gt4vita/gt4.iso\n";

// Earlier defaults. An untouched copy on the card is replaced by the current defaults; an
// edited one is kept.
const char *const kOldDefaultOptions[] = {
    // 00.04
    "# GT4Vita options. KEY=VALUE sets a switch, lines starting with - are runner arguments\n"
    "# (for example --press 5000:cross). Delete this file to get the defaults back.\n"
    "\n"
    "# One thread (the threaded mode is not tested on the Vita yet).\n"
    "PS2_ONE_THREAD=1\n"
    "# GPU renderer (vitaGL; needs ur0:data/libshacccg.suprx). PS2_GS=cpu is the software\n"
    "# rasterizer (add PS2_DRAW_EVERY=60 to draw one frame per emulated second);\n"
    "# PS2_GS=none draws nothing (fastest, black screen).\n"
    "PS2_GS=hw\n"
    "# GT4_ISO=ux0:data/gt4vita/gt4.iso\n",
    // up to 00.03 (software renderer)
    "# GT4Vita options. KEY=VALUE sets a switch, lines starting with - are runner arguments\n"
    "# (for example --press 5000:cross). Delete this file to get the defaults back.\n"
    "\n"
    "# One thread (the threaded mode is not tested on the Vita yet).\n"
    "PS2_ONE_THREAD=1\n"
    "# Software rasterizer, but only for the two frames before every 60th: a snapshot per\n"
    "# emulated second. PS2_GS=none draws nothing (fastest, black screen).\n"
    "PS2_GS=cpu\n"
    "PS2_DRAW_EVERY=60\n"
    "# GT4_ISO=ux0:data/gt4vita/gt4.iso\n",
};

// Pressed only while card.ps2 does not exist yet: they take a blank card through the
// first-run dialogs (name "L", card format, introduction), skip the opening movie and stop
// at the title menu (Arcade Mode / Gran Turismo Mode, from about frame 4100); after that the
// pad is yours. A card with the save on it skips those dialogs, so the same frames would
// land on other screens. Frame numbers are emulated frames, so they hold at any speed.
const char *const kFirstRunPresses[] = {
    "300:start",  "600:cross",  "720:left",   "760:cross",  "800:right",  "840:cross",  "960:cross",
    "1150:cross", "1350:cross", "1450:right", "1500:cross", "1750:cross", "2000:cross", "2250:cross",
    "2500:cross", "2700:cross", "2900:cross", "3100:cross", "3300:cross", "3820:cross", "3940:cross",
    "4060:cross"};

std::vector<std::string> g_args;
std::vector<char *> g_argv;

std::string read_options() {
    const std::string path = kDir + "/options.txt";
    if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
        std::string text;
        char buffer[4096];
        for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) text.append(buffer, n);
        std::fclose(f);
        if (std::none_of(std::begin(kOldDefaultOptions), std::end(kOldDefaultOptions), [&](const char *old) { return text == old; })) return text;
    }
    if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
        std::fputs(kDefaultOptions, f);
        std::fclose(f);
        std::fprintf(stderr, "[vita] wrote default %s\n", path.c_str());
    }
    return kDefaultOptions;
}

}

double vita_free_mb() {
    SceKernelFreeMemorySizeInfo info{};
    info.size = sizeof info;
    if (sceKernelGetFreeMemorySize(&info) < 0) return 0.0;
    return static_cast<double>(info.size_user) / (1024.0 * 1024.0);
}

void vita_keep_awake() { sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT); }

// Probe for a native build of the decompiled game (docs/PLAN.md, track B, B0): can this app own
// fixed virtual addresses, above all the PS2's 0x00100000-0x02000000 (the game's data holds raw
// pointers into it)? Through kubridge (kuKernelMemReserve). Test 42 tried all ranges on every
// start and crashed the whole Vita before anything reached the log. Now (PS2_PROBE_ADDR=1) each
// start tries ONE range, the next one each time (probe_next.txt holds which, advanced before the
// attempt, so a crash moves on too), and every step is appended to probe.txt and the file closed
// before the step runs, so the card shows how far it got.
void probe_note(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    const SceUID fd = sceIoOpen((kDir + "/probe.txt").c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd < 0) return;
    sceIoWrite(fd, line, static_cast<SceSize>(std::min(n, static_cast<int>(sizeof line) - 1)));
    sceIoClose(fd);
}

void probe_fixed_addresses() {
    static const struct { std::uint32_t addr, size; } kTry[] = {
        {0x00100000u, 0x01F00000u}, {0x01000000u, 0x01000000u}, {0x10000000u, 0x02000000u},
        {0x20000000u, 0x02000000u}, {0x40000000u, 0x02000000u}, {0x50000000u, 0x02000000u}, {0x00000000u, 0x02000000u},
    };
    constexpr int kCount = static_cast<int>(sizeof kTry / sizeof kTry[0]);
    const std::string state = kDir + "/probe_next.txt";
    int next = 0;
    if (FILE *f = std::fopen(state.c_str(), "r")) {
        if (std::fscanf(f, "%d", &next) != 1) next = 0;
        std::fclose(f);
    }
    if (next < 0 || next >= kCount) {
        std::fprintf(stderr, "[probe] all %d ranges tried (see probe.txt)\n", kCount);
        return;
    }
    if (FILE *f = std::fopen(state.c_str(), "w")) {
        std::fprintf(f, "%d\n", next + 1);
        std::fclose(f);
    }
    bool listed = false;
    for (const char *cfg : {"ur0:tai/config.txt", "ux0:tai/config.txt"}) {
        if (FILE *f = std::fopen(cfg, "r")) {
            char line[512];
            while (std::fgets(line, sizeof line, f))
                if (line[0] != '#' && std::strstr(line, "kubridge.skprx")) listed = true;
            std::fclose(f);
        }
    }
    const auto &t = kTry[next];
    probe_note("range %d of %d: 0x%08X size 0x%08X; kubridge in tai config: %s\n", next + 1, kCount, static_cast<unsigned>(t.addr),
               static_cast<unsigned>(t.size), listed ? "yes" : "no");
    if (!listed) return;
    void *a = reinterpret_cast<void *>(static_cast<std::uintptr_t>(t.addr));
    probe_note("  calling kuKernelMemReserve\n");
    const SceUID r = kuKernelMemReserve(&a, t.size, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW);
    probe_note("  reserve returned 0x%08X, address %p\n", static_cast<unsigned>(r), a);
    if (r < 0) return;
    probe_note("  calling kuKernelMemCommit (64 KB)\n");
    const int c = kuKernelMemCommit(a, 0x10000, KU_KERNEL_PROT_READ | KU_KERNEL_PROT_WRITE, nullptr);
    probe_note("  commit returned 0x%08X\n", static_cast<unsigned>(c));
    if (c >= 0) {
        probe_note("  writing and reading back\n");
        volatile std::uint32_t *w = static_cast<volatile std::uint32_t *>(a);
        w[0] = 0x47543456u;
        probe_note("  read back %s\n", w[0] == 0x47543456u ? "ok" : "WRONG");
        kuKernelMemDecommit(a, 0x10000);
    }
    probe_note("  freeing\n");
    sceKernelFreeMemBlock(r);
    probe_note("  done, the game goes on\n");
}

void vita_setup(int &argc, char **&argv) {
    sceIoMkdir(kDir.c_str(), 0777);
    if (std::freopen((kDir + "/log.txt").c_str(), "w", stderr)) std::setvbuf(stderr, nullptr, _IOLBF, 0);
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    SceKernelFreeMemorySizeInfo info{};
    info.size = sizeof info;
    sceKernelGetFreeMemorySize(&info);
    std::fprintf(stderr, "[vita] GT4Vita start: ARM %d MHz, free memory: user %.1f MB, cdram %.1f MB, phycont %.1f MB\n", scePowerGetArmClockFrequency(),
                 info.size_user / 1048576.0, info.size_cdram / 1048576.0, info.size_phycont / 1048576.0);
    std::fprintf(stderr, "[vita] %s\n", ps2::platform::choose_clock());
    {
        // Address map of this app, for the native-build pointer scheme (docs/STUDY_DECOMP.md 1.3).
        int on_stack = 0;
        static int in_data = 0;
        void *m1 = std::malloc(1 << 20), *m32 = std::malloc(32 << 20);
        const SceUID blk = sceKernelAllocMemBlock("addrprobe", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, 32 << 20, nullptr);
        void *bb = nullptr;
        if (blk >= 0) sceKernelGetMemBlockBase(blk, &bb);
        std::fprintf(stderr, "[vita] address map: code %p, data %p, stack %p, malloc 1 MB %p, malloc 32 MB %p, mem block 32 MB %p, g_ram %p\n",
                     reinterpret_cast<void *>(&vita_keep_awake), static_cast<void *>(&in_data), static_cast<void *>(&on_stack), m1, m32, bb,
                     static_cast<void *>(ps2::g_ram));
        if (blk >= 0) sceKernelFreeMemBlock(blk);
        std::free(m1);
        std::free(m32);
    }

    std::vector<std::string> extra;
    std::istringstream lines(read_options());
    for (std::string line; std::getline(lines, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '-') {
            std::istringstream words(line);
            for (std::string w; words >> w;) extra.push_back(w);
        } else if (const auto eq = line.find('='); eq != std::string::npos) {
            setenv(line.substr(0, eq).c_str(), line.substr(eq + 1).c_str(), 1);
        }
    }
    stability_options();  // PS2_SAFE=1, warnings for unknown PS2_ keys
    stability_start(kDir.c_str());  // crash report, log flush timer, stall watchdog
    // Test 42 ran it, all ranges at once, on every start and the Vita crashed: on request only.
    if (const char *e = std::getenv("PS2_PROBE_ADDR"); e && *e == '1') probe_fixed_addresses();
    const char *iso = std::getenv("GT4_ISO");
    const std::string card = kDir + "/card.ps2";
    g_args = {"ps2run", kDir + "/core.elf", "--extract-core", "--disc", iso ? iso : kDir + "/gt4.iso", "--memcard", card, "--window"};
    SceIoStat stat;
    if (sceIoGetstat(card.c_str(), &stat) < 0) {
        std::fprintf(stderr, "[vita] new memory card: pressing through the first-run screens\n");
        for (const char *press : kFirstRunPresses) g_args.insert(g_args.end(), {"--press", press});
    }
    g_args.insert(g_args.end(), extra.begin(), extra.end());
    std::string joined;
    for (const std::string &a : g_args) joined += " " + a;
    std::fprintf(stderr, "[vita] arguments:%s\n", joined.c_str());
    for (std::string &a : g_args) g_argv.push_back(a.data());
    g_argv.push_back(nullptr);
    argc = static_cast<int>(g_args.size());
    argv = g_argv.data();
}

// Room for vita-elf-create's tables after the code (see CMakeLists.txt, max-page-size): with
// the data segment on a 64 KB boundary this moves the code's end off the boundary it hit in
// test 49. If "Cannot allocate N bytes for SCE data" comes back, change the size.
extern "C" __attribute__((used)) const unsigned char gt4vita_link_pad[16384] = {1};
