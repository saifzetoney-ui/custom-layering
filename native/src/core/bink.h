// Bink2Scarlett.dll host imports: "video unavailable". Every movie open
// fails cleanly, so GTA VI takes its own no-movie paths and skips its videos.
//
// Evidence from the title's call sites (preferred base):
// - startup 0x1415e3c10: BinkSetOSFileCallbacks(4 callbacks), BinkSetMemory
//   (alloc, free), then BinkStartAsyncThread(i, 0) per worker; a zero result
//   records the thread count and continues (0x1415e3cc6).
// - 0x14442fcf8 tail-jumps to BinkSetSoundSystem(0x145f172c0, 0); the caller
//   ignores the result.
// - BinkOpenWithOptions(name, options, flags): 0x14442ebe6 branches to its
//   failure path on null (0x14442ec60); 0x14442f056 stores the handle and its
//   consumer (0x14442f0b0) checks it for null before use.
// - BinkGetPlatformInfo (0x14577fa36) and the async-thread stop calls
//   (0x14442fdd2) run only when the Bink thread count is nonzero.
// - BinkFreeGlobals runs at shutdown (0x14442fdff).
//
// The calls that take a movie handle can only receive null here, since no
// handle is ever issued; a non-null handle ends the run with a diagnostic.
// [Video] SkipMovies=0 leaves the Bink imports unbound (named traps). The way
// back to movies is mapping the title's own Bink2Scarlett.dll through the
// loader, as the reference project does.
#pragma once

#include "core/process.h"

#include <vector>

namespace xc::bink {

std::vector<HostImport> imports();

}  // namespace xc::bink
