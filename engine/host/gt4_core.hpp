#pragma once

#include <string>

// Writes Gran Turismo 4's main program, CORE.GT4 on the open disc, as the ELF the
// runner loads (the same bytes scripts/gt4_core.py produces). Lets a device build start
// from the disc image alone. Reports problems on stderr.
bool extract_gt4_core(const std::string &elf_path);
