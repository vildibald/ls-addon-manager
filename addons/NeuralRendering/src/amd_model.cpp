// SPDX-License-Identifier: GPL-3.0-only
// UNTESTED: written without access to an NVIDIA + AMD system. See amd_model.h.
#include "amd_model.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <thread>

namespace neural {
namespace {
void RuntimeLog(void *, int level, const char *message) {
    char line[1200];
    snprintf(line, sizeof(line), "[DLSSNR02 AMD runtime %d] %s\n", level, message ? message : "");
    OutputDebugStringA(line);
}
std::string Narrow(const std::wstring &w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    s.resize(strlen(s.c_str()));
    return s;
}
// The runtime loads its own nvapi64.dll, nvcuda.dll (the ZLUDA gate) and nvngx.dll by full
// path, but NVIDIA's network imports nvcuda.dll and nvapi64.dll by base name. On a system
// with an NVIDIA driver installed, a copy from the driver that is already in the process
// would answer those imports instead, far from here. Refuse explicitly rather than guess.
void RefuseForeignModules(const std::wstring &runtimeDir) {
    const auto root = std::filesystem::weakly_canonical(runtimeDir).wstring();
    for (const wchar_t *name : {L"nvcuda.dll", L"nvapi64.dll", L"nvngx.dll"}) {
        HMODULE loaded = GetModuleHandleW(name);
        if (!loaded)
            continue;
        wchar_t path[32768]{};
        GetModuleFileNameW(loaded, path, 32768);
        std::wstring p = std::filesystem::weakly_canonical(path).wstring();
        if (_wcsnicmp(p.c_str(), root.c_str(), root.size()) == 0)
            continue; // ours, from an earlier pipeline epoch
        throw std::runtime_error("AMD backend: " + Narrow(name) + " is already loaded from " + Narrow(p) +
                                 " (likely the NVIDIA driver). The AMD runtime needs its own copy; disable "
                                 "anything in LS that uses NVIDIA libraries (DLSS upscaler addon, overlays) "
                                 "and restart LS");
    }
}
} // namespace

dlss5nr_status AmdModel::Query() const {
    dlss5nr_status s{};
    s.struct_size = sizeof(s);
    if (status_ && context_)
        status_(context_, &s);
    return s;
}
std::string AmdModel::Status() const {
    const auto s = Query();
    return s.message;
}
dlss5nr_frame AmdModel::Frame(Resource &input, Resource &depth, Resource &motion, Resource &output, bool reset) const {
    dlss5nr_frame f{};
    f.struct_size = sizeof(f);
    f.input = input.object.Get();
    f.input_state = uint32_t(input.state);
    f.output = output.object.Get();
    f.output_state = uint32_t(output.state);
    f.width = width_;
    f.height = height_;
    f.depth = depth.object.Get();
    f.depth_state = uint32_t(depth.state);
    f.depth_width = depth.width;
    f.depth_height = depth.height;
    f.depth_inverted = 0; // Constant depth 1: a compatibility input, not geometry.
    f.motion = motion.object.Get();
    f.motion_state = uint32_t(motion.state);
    f.motion_width = motion.width;
    f.motion_height = motion.height;
    // Estimated flow: working pixels, current -> previous capture, which is the runtime's convention.
    f.motion_scale_x = f.motion_scale_y = 1.f;
    f.hdr = 0; // The working proxy is already display encoded (ENCODING_DISPLAY).
    f.reset = reset ? 1 : 0;
    return f;
}

void AmdModel::Initialize(Gpu &gpu, Resource &input, Resource &depth, Resource &motion, Resource &output,
                          const std::wstring &runtimeDir, const std::wstring &model, const std::wstring &dataDir,
                          uint32_t width, uint32_t height, const ModelSettings &m, unsigned passes) {
    if (runtimeDir.empty())
        throw std::runtime_error("AMD backend: select the dlss5nr runtime folder");
    const auto dll = std::filesystem::path(runtimeDir) / L"dlss5nr_runtime.dll";
    if (!std::filesystem::exists(dll))
        throw std::runtime_error("AMD backend: dlss5nr_runtime.dll not found in " + Narrow(runtimeDir));
    RefuseForeignModules(runtimeDir);
    runtime_ = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!runtime_)
        throw std::runtime_error("AMD backend: could not load dlss5nr_runtime.dll (Windows error " +
                                 std::to_string(GetLastError()) + "); is the AMD HIP SDK installed?");
#define NR_BIND(field, name)                                                                                         \
    field = reinterpret_cast<decltype(field)>(GetProcAddress(runtime_, name));                                         \
    if (!field)                                                                                                        \
        throw std::runtime_error("AMD backend: dlss5nr_runtime.dll does not export " name);
    NR_BIND(create_, "dlss5nr_create");
    NR_BIND(destroy_, "dlss5nr_destroy");
    NR_BIND(defaults_, "dlss5nr_default_settings");
    NR_BIND(set_, "dlss5nr_set_settings");
    NR_BIND(processQueue_, "dlss5nr_process_queue");
    NR_BIND(present_, "dlss5nr_present");
    NR_BIND(status_, "dlss5nr_get_status");
#undef NR_BIND
    width_ = width;
    height_ = height;

    // Empty: runtimeDir\cache, where the package ships its translation cache (ComputeCache).
    if (!dataDir.empty())
        std::filesystem::create_directories(dataDir);
    dlss5nr_create_info info{};
    info.struct_size = sizeof(info);
    info.device = gpu.device.Get();
    info.runtime_dir = runtimeDir.c_str();
    info.snippet_path = model.empty() ? nullptr : model.c_str();
    info.data_dir = dataDir.empty() ? nullptr : dataDir.c_str();
    info.log = RuntimeLog;
    const int created = create_(&info, &context_);
    if (created != 0 || !context_)
        throw std::runtime_error("AMD backend: dlss5nr_create failed (" + std::to_string(created) + ")");

    dlss5nr_settings s{};
    defaults_(&s);
    s.struct_size = sizeof(s);
    s.enabled = 1;
    s.resolution_scale = 1.f; // The pipeline already downsampled to the working resolution.
    s.style = int32_t(m.style);
    // The runtime documents 0..1 for these; values above 1 are passed on as the NVIDIA path does.
    s.intensity = m.intensity;
    s.local_tone = m.localTone;
    s.local_structure = m.localStructure;
    s.skin_structure = m.autoMask ? m.skinStructure : 0.f;
    s.encoding = DLSS5NR_ENCODING_DISPLAY;
    s.exposure_mode = DLSS5NR_EXPOSURE_FIXED;
    s.exposure = 1.f;
    // REPLACE leaves the network image in the output; the addon's pinned OptiScaler shader composes.
    s.composition = DLSS5NR_COMPOSITION_REPLACE;
    s.detail_strength = 1.f;
    s.colour_strength = 1.f;
    s.follow_motion = 1;
    s.network_history = 1;
    s.passes = int32_t(std::clamp(passes, 1u, 8u));
    s.keep_local_tone = 0; // Same as the NVIDIA multipass chain: later passes without local tone.
    s.blend_frames = 0;
    s.network_preset = int32_t(m.preset);
    set_(context_, &s);

    // The network loads on the runtime's own thread and frames pass through until it, and the
    // feature for this size, exist. Drive it with the slot-0 resources until the first real
    // result, so captures never receive an unenhanced image as if it were enhanced.
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        const uint32_t before = Query().results;
        auto frame = Frame(input, depth, motion, output, true);
        const int r = processQueue_(context_, gpu.queue.Get(), &frame);
        present_(context_, gpu.queue.Get());
        const uint64_t done = gpu.Signal();
        if (!gpu.Wait(done, 30000))
            throw std::runtime_error("AMD backend: GPU did not finish the warm-up frame");
        if (r != 0)
            throw std::runtime_error("AMD backend: dlss5nr_process_queue refused the frame (" + std::to_string(r) +
                                     ")");
        const auto st = Query();
        if (st.state == DLSS5NR_STATE_FAILED)
            throw std::runtime_error(std::string("AMD backend: ") + st.message);
        if (st.state == DLSS5NR_STATE_RUNNING && st.results > before)
            break;
        if (std::chrono::steady_clock::now() - start > std::chrono::minutes(3))
            throw std::runtime_error("AMD backend: the network produced no result within 3 minutes (" +
                                     std::string(st.message) + "). Is the translation cache complete for this GPU?");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void AmdModel::Evaluate(Gpu &gpu, Resource &input, Resource &depth, Resource &motion, Resource &output, bool reset) {
    if (!context_)
        throw std::runtime_error("AMD backend is not initialized");
    // A frame the runtime does not evaluate (network briefly busy) comes back as a copy of the
    // input. Try the same capture again for a bounded time; never hand LS an unenhanced frame.
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        const uint32_t before = Query().results;
        auto frame = Frame(input, depth, motion, output, reset);
        const int r = processQueue_(context_, gpu.queue.Get(), &frame);
        if (r != 0)
            throw std::runtime_error("AMD backend: dlss5nr_process_queue refused the frame (" + std::to_string(r) +
                                     ")");
        const auto st = Query();
        if (st.results > before)
            break;
        if (st.state == DLSS5NR_STATE_FAILED)
            throw std::runtime_error(std::string("AMD backend: ") + st.message);
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(3))
            throw std::runtime_error("AMD backend: the network skipped this capture for 3 s (" +
                                     std::string(st.message) + ")");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    // Advances the runtime's frame counter so the next capture keeps the network's history.
    present_(context_, gpu.queue.Get());
}

bool AmdModel::Shutdown() {
    if (context_ && destroy_)
        destroy_(context_);
    context_ = nullptr;
    // Keep the runtime module loaded: ZLUDA and the HIP runtime are not designed to unload
    // and reload inside one process; a later epoch reuses the same module.
    return true;
}
} // namespace neural
