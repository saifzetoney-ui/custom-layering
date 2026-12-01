// The console's audio hardware, emulated far enough that the title's audio
// init succeeds; output is muted (AcpHal.dll and xapu.dll host imports).
//
// GTA VI has no no-audio path: refusing ApuCreateHeap asserts through four
// layers (0x1443ad94e, 0x1443a657e, 0x1425a4ca0, 0x142425df4) and then writes
// through a null pointer at 0x1457f9a81. So the hardware has to exist:
//
// - APU heap: zeroed host memory with 32-bit device addresses (from 0x10000;
//   0 means none). The title asks for ApuCreateHeap(0x1c700000, 0x226e00) at
//   0x1443ad933; blocks are allocated individually, the sizes are recorded.
// - SHAPE context arrays (six counts in, six arrays and device addresses out)
//   allocated from the heap.
// - The audio coprocessor (AcpHalCreate): not COM; slot 0 is connect(commands,
//   messages), called with (0x1000, 0x1000) at 0x1443aedba. Every command
//   completes at once: message registrations take effect, flowgraphs complete,
//   commands with an id are acknowledged in the message queue, and a command's
//   notification word (an APU address) is set to 1.
// - xapu (XApuConnect at 0x1443aee69): connections, streams and one result per
//   command, in order. PROCESS writes silence: for Opus packets the length
//   comes from the packet's TOC (RFC 6716 3.1), for conversion kinds one
//   output chunk.
//
// Not emulated yet, hence muted: XMA decoding into output rings, Opus
// decoding, SHAPE mixing, and output through WASAPI. Layouts and the
// acknowledgement scheme follow the reference project's audio modules
// (VIctory family, GPL-3.0; read for behaviour, code written anew).
// [Audio] Emulate=0 leaves these imports unbound (named traps).
#pragma once

#include "core/process.h"

#include <cstdint>
#include <span>
#include <vector>

namespace xc::apu {

std::vector<HostImport> imports();

// Samples per channel at 48 kHz in one Opus packet, from its TOC; 0 if malformed.
std::uint32_t opus_packet_frames(std::span<const std::uint8_t> packet);

}  // namespace xc::apu
