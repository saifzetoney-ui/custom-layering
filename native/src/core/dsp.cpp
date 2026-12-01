#include "core/dsp.h"

#include "core/com.h"
#include "core/config.h"
#include "core/text.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

namespace xc::dsp {

namespace {

constexpr const char* kLibrary = "chad.dll";
constexpr std::uint32_t kConvolution = 1;
constexpr std::uint32_t kStereoOptions = 2 | 8;       // option bits that need a stereo stream
constexpr std::uint32_t kNotForConvolution = 4;       // an option a convolution refuses

struct Dsp {
    std::uint32_t max_streams;
    std::mutex lock;
    std::uint32_t active = 0;
};

#pragma pack(push, 1)
// What activation describes.
struct StreamDesc {
    std::uint32_t kind, options, frames, channels, ir_floats;
    const float* ir;
};
#pragma pack(pop)

// The status block a stream's owner polls.
struct Status {
    std::atomic<std::uint32_t> submitted{0}, completed{0}, reserved{0};
    std::atomic<std::int32_t> result{S_OK};
};
static_assert(sizeof(Status) == 16);

struct Stream {
    Dsp* dsp;
    std::uint32_t frames, channels;
    Status status;
};

// One block of work.
struct Command {
    float gains[2];
    const float* input;
    float* output;
    std::uint64_t reserved;
};

bool valid(const StreamDesc& desc) {
    const bool shape = desc.kind == kConvolution
                           ? (desc.channels == 1 || desc.channels == 2) && (desc.frames == 0x200 || desc.frames == 0x400) &&
                                 !(desc.options & kNotForConvolution)
                           : desc.channels == 1 && (desc.frames == 0x200 || desc.frames == 0x400 || desc.frames == 0x800);
    return shape && (!(desc.options & kStereoOptions) || desc.channels == 2);
}

HRESULT __stdcall dsp_connect(void* base, std::uint32_t base_length, std::uint32_t ir_seconds, std::uint32_t max_streams,
                              std::uint32_t max_channels, Dsp** out) {
    if (!base || base_length < 0x1'0000 || base_length > 0x1F40'0000 || ir_seconds > 0x80 || max_streams > 0x100 ||
        max_channels > 2)
        return E_INVALIDARG;
    if (!out) return E_POINTER;
    *out = new Dsp{max_streams};
    eprintln("Audio: DSP connected ({:#x} bytes, {} s impulse responses, {} streams, {} channel(s)); output muted",
             base_length, ir_seconds, max_streams, max_channels);
    return S_OK;
}

HRESULT __stdcall dsp_disconnect(Dsp* dsp) {
    if (!dsp) return E_INVALIDARG;
    delete dsp;
    return S_OK;
}

HRESULT __stdcall dsp_activate(Dsp* dsp, const StreamDesc* desc, const Status** status, Stream** stream) {
    if (!status || !stream) return E_POINTER;
    if (!dsp || !desc) return E_INVALIDARG;
    StreamDesc d;
    std::memcpy(&d, desc, sizeof d);
    if (!valid(d)) return E_INVALIDARG;
    {
        std::lock_guard guard(dsp->lock);
        if (dsp->active >= dsp->max_streams) return E_OUTOFMEMORY;
        ++dsp->active;
    }
    auto* created = new Stream{dsp, d.frames, d.channels, {}};
    *status = &created->status;
    *stream = created;
    return S_OK;
}

HRESULT __stdcall dsp_deactivate(Stream* stream) {
    if (!stream) return E_INVALIDARG;
    {
        std::lock_guard guard(stream->dsp->lock);
        --stream->dsp->active;
    }
    delete stream;
    return S_OK;
}

// Completes the command at once; its output block is silence (muted).
HRESULT __stdcall dsp_submit(Stream* stream, const Command* command, std::uint32_t* ticket) {
    if (!stream || !command) return E_INVALIDARG;
    Command c;
    std::memcpy(&c, command, sizeof c);
    if (c.output) std::memset(c.output, 0, std::size_t{stream->frames} * stream->channels * sizeof(float));
    const std::uint32_t next = stream->status.submitted.fetch_add(1, std::memory_order_acq_rel) + 1;
    stream->status.result.store(S_OK, std::memory_order_release);
    stream->status.completed.store(next, std::memory_order_release);
    if (ticket) std::memcpy(ticket, &next, sizeof next);
    return S_OK;
}

}  // namespace

std::vector<HostImport> imports() {
    if (!config::get_bool("Audio", "Emulate", true)) return {};
    return {
        {kLibrary, "XDspConnectWithMaximumStreamLimit", com::fn(&dsp_connect)},
        {kLibrary, "XDspDisconnect", com::fn(&dsp_disconnect)},
        {kLibrary, "XDspActivate", com::fn(&dsp_activate)},
        {kLibrary, "XDspDeactivate", com::fn(&dsp_deactivate)},
        {kLibrary, "XDspSubmitCommand", com::fn(&dsp_submit)},
    };
}

}  // namespace xc::dsp
