// what the patches read and write guest memory with, on top of kernel's and hle.h's
#pragma once
#include <bit>
#include <cstdint>

#include "kernel/kernel.h"

// a pointer the title may hold: past the null pages, below the kernel's half
inline bool GuestOk(uint32_t addr) { return addr >= 0x10000u && addr < 0xC0000000u; }

inline void WF(uint32_t addr, float value) { kernel::W32(addr, std::bit_cast<uint32_t>(value)); }
