// chad.dll host imports: the console's audio DSP, emulated far enough to
// work; output is muted (silence).
//
// A title connects once with a memory block, activates streams (block
// transforms such as impulse-response convolution for reverb and in-world
// speakers), and submits one command per block (gains, input, output). A
// stream's status block holds the ticket of the last completed command in
// its second word and that command's result in its fourth; the title checks
// it a block later and treats a late command as an overrun, so commands
// complete when submitted.
//
// GTA VI's calls (preferred base): XDspConnectWithMaximumStreamLimit(base,
// length, ir_seconds, 0x80 streams, 1 channel, out) at 0x145b5262e, success
// tested with sete; XDspActivate(dsp, desc, status, stream) at 0x1411d475d;
// XDspSubmitCommand(stream, command, ticket) at 0x144e5b20d.
//
// Not computed yet, hence silent outputs: the convolutions and other
// transforms. Structures and the completion scheme follow the reference
// project's DSP module (VIctory family, GPL-3.0; read for behaviour, code
// written anew), which computes mono 1024-frame convolutions.
// [Audio] Emulate=0 leaves these imports unbound along with the APU's.
#pragma once

#include "core/process.h"

#include <vector>

namespace xc::dsp {

std::vector<HostImport> imports();

}  // namespace xc::dsp
