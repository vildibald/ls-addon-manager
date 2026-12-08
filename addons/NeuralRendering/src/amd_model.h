// SPDX-License-Identifier: GPL-3.0-only
//
// AMD backend for the NR model: drives RedDukeDev's dlss5nr_runtime.dll (MIT, see
// licenses/dlss5-nr-amd-custom-MIT.txt), which runs NVIDIA's nvngx_dlssnr.dll on a
// Radeon through ZLUDA and native HIP kernels. The runtime is loaded dynamically from a
// user-selected folder; it, ZLUDA and the translation cache are never bundled here.
//
// UNTESTED: written without access to an NVIDIA + AMD system. See the draft PR.
#pragma once
#include "gpu.h"
#include "model.h"
#include "../third_party/dlss5nr/dlss5nr.h"
#include <string>

namespace neural {
class AmdModel {
  public:
    AmdModel() = default;
    AmdModel(const AmdModel &) = delete;
    AmdModel &operator=(const AmdModel &) = delete;
    ~AmdModel() { Shutdown(); }

    // runtimeDir holds dlss5nr_runtime.dll with its zluda\ and kernels\ folders (the
    // layout of the dlss5-nr-amd-custom package's OptiScaler\dlss5nr folder).
    // Blocks until the network has produced its first result at this working size, so
    // that Process never passes an unenhanced original through as if it were enhanced.
    // depth is the pipeline's constant-depth guide: the runtime only uses motion when depth is given.
    void Initialize(Gpu &, Resource &input, Resource &depth, Resource &motion, Resource &output,
                    const std::wstring &runtimeDir, const std::wstring &model, const std::wstring &dataDir,
                    uint32_t width, uint32_t height, const ModelSettings &, unsigned passes);
    // Linear mode: everything that writes input/motion must already be submitted to
    // gpu.queue. The runtime queues capture, network (GPU-side fence wait) and its output
    // on the same queue, so work submitted afterwards observes the network's answer.
    // output receives the network image laid on the working proxy (REPLACE composition),
    // ready for the addon's own pinned OptiScaler Resolve.
    void Evaluate(Gpu &, Resource &input, Resource &depth, Resource &motion, Resource &output, bool reset);
    // The GPU must have finished every frame that used the runtime.
    bool Shutdown();
    std::string Status() const;

  private:
    using CreateFn = int (*)(const dlss5nr_create_info *, dlss5nr_context **);
    using DestroyFn = void (*)(dlss5nr_context *);
    using DefaultsFn = void (*)(dlss5nr_settings *);
    using SetFn = void (*)(dlss5nr_context *, const dlss5nr_settings *);
    using ProcessQueueFn = int (*)(dlss5nr_context *, ID3D12CommandQueue *, const dlss5nr_frame *);
    using PresentFn = void (*)(dlss5nr_context *, ID3D12CommandQueue *);
    using StatusFn = void (*)(dlss5nr_context *, dlss5nr_status *);

    HMODULE runtime_ = nullptr;
    dlss5nr_context *context_ = nullptr;
    CreateFn create_ = nullptr;
    DestroyFn destroy_ = nullptr;
    DefaultsFn defaults_ = nullptr;
    SetFn set_ = nullptr;
    ProcessQueueFn processQueue_ = nullptr;
    PresentFn present_ = nullptr;
    StatusFn status_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    dlss5nr_frame Frame(Resource &input, Resource &depth, Resource &motion, Resource &output, bool reset) const;
    dlss5nr_status Query() const;
};
} // namespace neural
