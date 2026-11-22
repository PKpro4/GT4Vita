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

#include "ps2/platform.hpp"

#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>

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
