#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/RuntimeSwitches.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "prx/libc/include/GuestWriteWatch.hpp"
#include "Recompiler.hpp"
#include "VulkanTestDevice.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using AgcDriver::Graphics::Require;
using ShaderRecompiler::ShaderStage;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 64;
constexpr std::uint32_t TextureBytes = Width * Height * 4;
constexpr std::uint32_t Stride = 48;
constexpr std::uint32_t MaxRecords = 40000;
constexpr std::uint32_t DefaultRecords = 1024;
constexpr std::uint32_t Spare = 8;
constexpr std::uint32_t Lanes = 64;
constexpr std::uint32_t Format32Float = 22;
constexpr std::uint32_t Type2D = 9;
constexpr std::uint32_t SecondLevelOnly = (1u << 12u) | (1u << 16u);
constexpr std::uint32_t TwoLevels = 1u << 4u;
constexpr std::size_t PageBytes = 65536;

std::uint32_t Records = DefaultRecords;

alignas(256) std::array<std::uint32_t, MaxRecords> Keys{};
alignas(256) std::array<std::uint32_t, Lanes * 4> Output{};
alignas(256) std::array<std::uint32_t, 32> Srt{};

alignas(256) constexpr std::array<std::uint32_t, 28> TableCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0x8f108202u, 0xf4200444u,
    0x20000000u, 0x9312b011u, 0xf42c0802u, 0x24000000u, 0x360200bfu, 0x7e020d01u, 0x060202f0u, 0x100202ffu,
    0x3c800000u, 0x7e0402ffu, 0x3c000000u, 0xf09c8f08u, 0x01090401u, 0x7e120202u, 0x34101286u, 0x4a101100u,
    0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};

alignas(256) constexpr std::array<std::uint32_t, 30> FullTableCode{
    0xf4080100u, 0xfa000000u, 0xf4080200u, 0xfa000010u, 0xf4080700u, 0xfa000020u, 0x8f108202u, 0xf4200444u,
    0x20000000u, 0x9312b011u, 0xf4280802u, 0x24000000u, 0xf42c0902u, 0x24000010u, 0x360200bfu, 0x7e020d01u,
    0x060202f0u, 0x100202ffu, 0x3c800000u, 0x7e0402ffu, 0x3c000000u, 0xf09c0f08u, 0x01090401u, 0x7e120202u,
    0x34101286u, 0x4a101100u, 0x34101084u, 0xe0781000u, 0x80070408u, 0xbf810000u,
};

constexpr std::array<std::uint32_t, 4> PointClamp{0x92u, (4u * 256u) << 12u, 0u, 0u};

std::uint64_t AddressOf(const void* data) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data));
}

std::size_t RoundUp(std::size_t value) {
    return (value + PageBytes - 1u) / PageBytes * PageBytes;
}

std::array<std::uint32_t, 4> Image(const void* texels) {
    const auto address = AddressOf(texels);
    return {static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (Format32Float << 20u) | (((Width - 1u) & 3u) << 30u), ((Width - 1u) >> 2u) | ((Height - 1u) << 14u) | (1u << 31u), 0xfacu | (Type2D << 28u)};
}

std::array<std::uint32_t, 4> Buffer(const void* base, std::uint32_t bytes) {
    const auto address = AddressOf(base);
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu), bytes, 0x31016facu};
}

std::uint8_t* AllocateLoose(std::size_t bytes) {
#ifdef _WIN32
    return static_cast<std::uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
#else
    void* mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return mapped == MAP_FAILED ? nullptr : static_cast<std::uint8_t*>(mapped);
#endif
}

void ReleaseLoose(std::uint8_t* memory, std::size_t bytes) {
#ifdef _WIN32
    static_cast<void>(bytes);
    VirtualFree(memory, 0, MEM_RELEASE);
#else
    munmap(memory, bytes);
#endif
}

class GuestBlock {
public:
    GuestBlock(bool looseTexels, std::uint32_t watchedTextures = 0u) : tableBytes(RoundUp(static_cast<std::size_t>(Records) * Stride)), texelBytes(RoundUp(static_cast<std::size_t>(Records + Spare) * TextureBytes)), total(tableBytes + (looseTexels ? RoundUp(static_cast<std::size_t>(watchedTextures) * TextureBytes) : texelBytes)), watched(watchedTextures) {
#ifdef _WIN32
        block = static_cast<std::uint8_t*>(GuestArena::GuestArenaAllocate_nid_postfix(total, PageBytes));
        if (block != nullptr) GuestArena::GuestArenaCommit_nid_postfix(block, total, PAGE_READWRITE, total);
#else
        constexpr std::uintptr_t alignment = PageBytes;
        void* mapped = mmap(nullptr, total + alignment, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped != MAP_FAILED) {
            const auto begin = reinterpret_cast<std::uintptr_t>(mapped);
            const auto aligned = (begin + alignment - 1) & ~(alignment - 1);
            if (aligned != begin) munmap(mapped, aligned - begin);
            if (aligned + total != begin + total + alignment) munmap(reinterpret_cast<void*>(aligned + total), begin + alignment - aligned);
            block = reinterpret_cast<std::uint8_t*>(aligned);
            GuestWriteWatch::GuestWriteWatchRegister_nid_postfix(block, total);
        }
#endif
        Require(block != nullptr, "image table large: cannot allocate the guest block");
        GuestAllocations::Mutation().Add(block, total, true, true, true);
        if (looseTexels) {
            loose = AllocateLoose(texelBytes + PageBytes);
            Require(loose != nullptr, "image table large: cannot allocate the texels outside the guest block");
            texels = reinterpret_cast<std::uint8_t*>((reinterpret_cast<std::uintptr_t>(loose) + PageBytes - 1u) / PageBytes * PageBytes);
        } else {
            texels = block + tableBytes;
        }
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    ~GuestBlock() {
        GuestAllocations::Mutation().Remove(block);
#ifdef _WIN32
        GuestArena::GuestArenaReset_nid_postfix(block, total);
        GuestArena::GuestArenaRelease_nid_postfix(block, total);
#else
        munmap(block, total);
        GuestWriteWatch::GuestWriteWatchUnregister_nid_postfix(block, total);
#endif
        if (loose != nullptr) ReleaseLoose(loose, texelBytes + PageBytes);
    }

    std::uint32_t* Table() const { return reinterpret_cast<std::uint32_t*>(block); }
    float* Texels(std::uint32_t texture) const { return reinterpret_cast<float*>((texture < watched ? block + tableBytes : texels) + static_cast<std::size_t>(texture) * TextureBytes); }

private:
    std::size_t tableBytes;
    std::size_t texelBytes;
    std::size_t total;
    std::uint32_t watched;
    std::uint8_t* block = nullptr;
    std::uint8_t* loose = nullptr;
    std::uint8_t* texels = nullptr;
};

void SetRecord(const GuestBlock& block, std::uint32_t record, std::uint32_t texture) {
    auto* words = block.Table() + static_cast<std::size_t>(record) * (Stride / 4u);
    std::fill(words, words + Stride / 4u, 0u);
    std::copy(PointClamp.begin(), PointClamp.end(), words);
    const auto image = Image(block.Texels(texture));
    std::copy(image.begin(), image.end(), words + 4);
}

void Fill(const GuestBlock& block, std::uint32_t texture, float bias) {
    for (std::uint32_t texel = 0; texel < Width * Height; ++texel) block.Texels(texture)[texel] = bias + static_cast<float>(texture) * 100.0f + static_cast<float>(texel);
}

ShaderRecompiler::RecompileResult Compile(AgcDriver::VulkanDevice& device, const GuestBlock& block, std::uint32_t* srt = Srt.data(), const std::uint32_t* keys = Keys.data(), std::span<const std::uint32_t> code = TableCode) {
    const auto srtAddress = AddressOf(srt);
    const std::array<std::uint32_t, 2> userData{static_cast<std::uint32_t>(srtAddress), static_cast<std::uint32_t>(srtAddress >> 32u)};
    const std::span<const std::uint32_t> table(block.Table(), static_cast<std::size_t>(Records) * Stride / 4u);
    const std::array<ShaderRecompiler::MemoryRegion, 4> memory{{
        {AddressOf(code.data()), std::as_bytes(code)},
        {srtAddress, std::as_bytes(std::span(srt, Srt.size()))},
        {AddressOf(table.data()), std::as_bytes(table)},
        {AddressOf(keys), std::as_bytes(std::span(keys, Records))},
    }};
    const ShaderRecompiler::ShaderComputeStageInfo compute{{Lanes, 1, 1}, 0u, {true, false, false}, false, 1};
    const ShaderRecompiler::RecompileRequest request{
        {ShaderStage::Compute, AddressOf(code.data()), code, 0, {}},
        {64, 0, userData, compute, std::nullopt, std::nullopt, memory},
        device.Target(),
        {0, 0, 0, 128}
    };
    auto result = ShaderRecompiler::Recompile(request);
    const auto binding = std::find_if(result.bindings.begin(), result.bindings.end(), [](const ShaderRecompiler::DescriptorBinding& candidate) { return candidate.role == ShaderRecompiler::DescriptorRole::ImageTable; });
    Require(binding != result.bindings.end() && binding->guestDescriptor.size() == static_cast<std::size_t>(Records) * 8u, "image table large: the shader does not bind the whole table");
    return result;
}

std::vector<std::uint32_t> Dispatch(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record, double& milliseconds, std::span<const std::uint32_t> code) {
    Keys[0] = record;
    std::fill(Output.begin(), Output.end(), 0xdeadbeefu);
    const auto start = std::chrono::steady_clock::now();
    device.Dispatch(result, 1, 1, 1, {}, AddressOf(code.data()));
    device.WaitIdle();
    milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::vector<std::uint32_t> red(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) red[lane] = Output[lane * 4u];
    return red;
}

std::vector<std::uint32_t> Row(const float* texels) {
    std::vector<std::uint32_t> row(Lanes);
    for (std::uint32_t lane = 0; lane < Lanes; ++lane) row[lane] = std::bit_cast<std::uint32_t>(texels[lane % Width]);
    return row;
}

struct Step {
    std::uint64_t compared;
    std::uint64_t used;
    std::uint64_t skipped;
};

Step Sample(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record, const float* expected, const std::string& what, std::span<const std::uint32_t> code = TableCode) {
    const auto before = AgcDriver::Graphics::ImageTableReuses();
    double milliseconds = 0.0;
    const auto red = Dispatch(device, result, record, milliseconds, code);
    const auto after = AgcDriver::Graphics::ImageTableReuses();
    Require(red == Row(expected), "image table large: " + what + " sampled the wrong texels");
    std::printf("image table large: %s: %.1f ms, %llu compared ahead, %llu used, %llu lookups skipped\n", what.c_str(), milliseconds, static_cast<unsigned long long>(after.precompared - before.precompared), static_cast<unsigned long long>(after.precompareUsed - before.precompareUsed), static_cast<unsigned long long>(after.lookupsSkipped - before.lookupsSkipped));
    return {after.precompared - before.precompared, after.precompareUsed - before.precompareUsed, after.lookupsSkipped - before.lookupsSkipped};
}

ShaderRecompiler::RecompileResult CompileForProofs(AgcDriver::VulkanDevice& device, const GuestBlock& block, const GuestBlock& buffers) {
    auto* srt = buffers.Table();
    auto* output = srt + 64u;
    auto* keys = srt + 1024u;
    std::fill(srt, srt + 64u, 0u);
    for (std::uint32_t record = 0; record < Records; ++record) keys[record] = record;
    const auto tableView = Buffer(block.Table(), Records * Stride);
    const auto keyView = Buffer(keys, Records * static_cast<std::uint32_t>(sizeof(std::uint32_t)));
    const auto outputView = Buffer(output, static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(tableView.begin(), tableView.end(), srt);
    std::copy(keyView.begin(), keyView.end(), srt + 4);
    std::copy(outputView.begin(), outputView.end(), srt + 8);
    return Compile(device, block, srt, keys);
}

std::array<std::uint64_t, 3> CompareLevels(const AgcDriver::Graphics::Context& context, ShaderRecompiler::RecompileResult result, std::uint32_t minLod) {
    using AgcDriver::Graphics::ShaderResources;
    const auto table = std::find_if(result.bindings.begin(), result.bindings.end(), [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ImageTable; });
    for (std::size_t element = 0; element < Records; ++element) {
        auto* words = table->guestDescriptor.data() + element * 8u;
        words[1] = (words[1] & ~(0xfffu << 8u)) | (minLod << 8u);
        words[3] = (words[3] & ~(0xfu << 16u)) | (1u << 16u);
        words[5] = (words[5] & ~(0xfu << 4u)) | (1u << 4u);
    }
    const AgcDriver::Graphics::CompiledShader shader{ShaderStage::Compute, &result, 0};
    std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
    const auto used = [](const auto& step) {
        AgcDriver::GuestMemory::BumpCollectEpoch();
        const auto before = AgcDriver::Graphics::ImageTableReuses().precompareUsed;
        step();
        return AgcDriver::Graphics::ImageTableReuses().precompareUsed - before;
    };
    std::shared_ptr<ShaderResources> resources;
    const auto build = [&] { resources = std::make_shared<ShaderResources>(context, shader); };
    used(build);
    const auto built = used(build);
    const auto before = AgcDriver::Graphics::ImageTableReuses().lookupsSkipped;
    const auto reused = std::make_shared<ShaderResources>(context, shader);
    const auto skipped = AgcDriver::Graphics::ImageTableReuses().lookupsSkipped - before;
    const auto proved = used([&] { Require(resources->Reusable() && resources->Revalidate(shader), "image table large: a table of two-level textures was not proved current"); });
    return {built, proved, skipped};
}

void CompareClamped(const AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result) {
    auto lane = device.graphicsContext();
    if (!lane.imageViewMinLod && !lane.imageViewMinLodExtension) {
        std::puts("image table large: the device has no VK_EXT_image_view_min_lod, the clamped entries are skipped");
        return;
    }
    lane.imageViewMinLod = false;
    lane.imageViewMinLodExtension = true;
    lane.shaderImageMinLod = true;
    const auto plain = CompareLevels(lane, result, 0u);
    const auto clamped = CompareLevels(lane, result, 0x80u);
    std::printf("image table large: compares used by a build and a proof: %llu and %llu, with a minimum LOD %llu and %llu; lookups a reused table skipped: %llu, with a minimum LOD %llu\n", static_cast<unsigned long long>(plain[0]), static_cast<unsigned long long>(plain[1]), static_cast<unsigned long long>(clamped[0]), static_cast<unsigned long long>(clamped[1]), static_cast<unsigned long long>(plain[2]), static_cast<unsigned long long>(clamped[2]));
    Require(plain[0] != 0u && plain[1] != 0u && plain[2] != 0u, "image table large: a table of two-level textures did not use its compares");
    Require(clamped == plain, "image table large: entries with a minimum LOD clamp did not use their compares");
}

void Prove(AgcDriver::VulkanDevice& device, const GuestBlock& block, bool parallel, bool loose, bool clamped, std::uint32_t written) {
    const GuestBlock buffers(false);
    const auto result = CompileForProofs(device, block, buffers);
    const AgcDriver::Graphics::CompiledShader shader{ShaderStage::Compute, &result, 0};
    for (const bool ahead : {true, false}) {
        AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoReresolveCompareAhead, !ahead);
        const std::string what = std::string(ahead ? "a proof that compares ahead" : "a proof with the compare ahead off");
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        AgcDriver::GuestMemory::BumpCollectEpoch();
        const auto resources = std::make_shared<AgcDriver::Graphics::ShaderResources>(device.graphicsContext(), shader);
        Require(resources->Reusable(), "image table large: the build for " + what + " is not reusable");
        AgcDriver::GuestMemory::BumpCollectEpoch();
        const auto before = AgcDriver::Graphics::ImageTableReuses();
        const auto start = std::chrono::steady_clock::now();
        Require(resources->Revalidate(shader), "image table large: " + what + " did not prove an unchanged table current");
        const auto milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        const auto after = AgcDriver::Graphics::ImageTableReuses();
        const auto compared = after.precompared - before.precompared;
        const auto used = after.precompareUsed - before.precompareUsed;
        std::printf("image table large: %s: %.1f ms, %llu compared ahead, %llu used\n", what.c_str(), milliseconds, static_cast<unsigned long long>(compared), static_cast<unsigned long long>(used));
        if (!parallel || !ahead) Require(compared == 0u && used == 0u, "image table large: " + what + " compared ahead with the switch off");
        else if (loose) Require(compared != 0u && used != 0u, "image table large: " + what + " over unwatched memory did not compare its entries ahead and use the results");
        Fill(block, written, ahead ? 0.375f : 0.125f);
        AgcDriver::GuestMemory::BumpCollectEpoch();
        Require(!resources->Revalidate(shader), "image table large: " + what + " kept a table with a texture the CPU wrote");
    }
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoReresolveCompareAhead, false);
    if (clamped) CompareClamped(device, result);
}

void ProveHinted(AgcDriver::VulkanDevice& device) {
    using AgcDriver::Graphics::ShaderResources;
    const GuestBlock block(false);
    const GuestBlock buffers(false);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        Fill(block, texture, 0.25f);
        SetRecord(block, texture, texture);
    }
    const auto result = CompileForProofs(device, block, buffers);
    const AgcDriver::Graphics::CompiledShader shader{ShaderStage::Compute, &result, 0};
    std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto address = AddressOf(block.Texels(0));
    const auto bytes = RoundUp(static_cast<std::size_t>(Records + Spare) * TextureBytes);
    AgcDriver::GuestMemory::Unwatch(address, bytes);
    if (AgcDriver::GuestMemory::UntrackedHint(address, bytes) == 0) {
#ifdef _WIN32
        Require(false, "image table large: textures that left the write watch have no untracked hint");
#endif
        std::puts("image table large: memory outside the write watch has no untracked hint here, the hinted case is skipped");
        return;
    }
    const auto measure = [](const std::string& what, const auto& step) {
        const auto before = AgcDriver::Graphics::ImageTableReuses();
        step();
        const auto after = AgcDriver::Graphics::ImageTableReuses();
        const auto compared = after.precompared - before.precompared;
        const auto used = after.precompareUsed - before.precompareUsed;
        const auto skipped = after.lookupsSkipped - before.lookupsSkipped;
        std::printf("image table large: hinted textures, %s: %llu compared ahead, %llu used, %llu lookups skipped\n", what.c_str(), static_cast<unsigned long long>(compared), static_cast<unsigned long long>(used), static_cast<unsigned long long>(skipped));
        return Step{compared, used, skipped};
    };
    const auto expectNone = [&](const std::string& what, const auto& step) {
        const auto measured = measure(what, step);
        Require(measured.compared == 0u && measured.used == 0u, "image table large: " + what + " compared textures ahead whose untracked hint did not change");
    };
    std::shared_ptr<ShaderResources> resources;
    const auto build = [&] { resources = std::make_shared<ShaderResources>(device.graphicsContext(), shader); };
    const auto prove = [&] { return resources->Revalidate(shader); };
    expectNone("the first build", build);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    measure("a build in the next epoch", build);
    Require(resources->Reusable(), "image table large: the build over hinted textures is not reusable");
    for (const char* what : {"a proof of the unchanged table", "a second proof of the unchanged table"}) {
        AgcDriver::GuestMemory::BumpCollectEpoch();
        expectNone(what, [&] { Require(prove(), std::string("image table large: ") + what + " failed over hinted textures"); });
    }
    for (std::uint32_t texture = 0; texture < Records; ++texture) Fill(block, texture, 0.25f);
    const auto proveAgain = [&](const char* what) {
        AgcDriver::GuestMemory::BumpCollectEpoch();
        return measure(what, [&] { Require(prove(), std::string("image table large: ") + what + " failed over hinted textures"); });
    };
    Require(proveAgain("a proof after the CPU stored the same bytes").compared == Records, "image table large: a proof did not compare the hinted textures the CPU stored to ahead");
    proveAgain("the proof after that");
    Require(proveAgain("the second proof after that").compared == 0u, "image table large: hinted textures were compared again after a compare found them unchanged");
    Fill(block, 51, 0.375f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    measure("a proof after a CPU write", [&] { Require(!prove(), "image table large: a proof kept a hinted texture the CPU wrote"); });

    for (int epoch = 0; epoch < 3; ++epoch) {
        AgcDriver::GuestMemory::BumpCollectEpoch();
        measure("a build that settles the hints", build);
    }
    const auto reused = measure("the same table in the same epoch", build);
    Require(reused.compared == 0u && reused.skipped == Records, "image table large: a reused table of unchanged hinted textures did not skip every lookup without a compare");
    constexpr std::size_t written = 49;
    const auto kept = resources->SampledTextures().at(written);
    Fill(block, written, 0.5f);
    const auto stored = measure("an entry the CPU wrote in the same epoch", build);
    Require(stored.skipped + 1u == Records && resources->SampledTextures().at(written) != kept, "image table large: a write to a hinted texture did not leave exactly its entry of the reused table to a full lookup");
}

ShaderRecompiler::RecompileResult SetUpTable(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    for (std::uint32_t texture = 0; texture < Records + Spare; ++texture) Fill(block, texture, 0.25f);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        SetRecord(block, texture, texture);
        Keys[texture] = texture;
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), Records * static_cast<std::uint32_t>(sizeof(std::uint32_t)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    const auto output = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(output.begin(), output.end(), Srt.begin() + 8);
    return Compile(device, block);
}

void ProveIndexed(AgcDriver::VulkanDevice& device) {
    using AgcDriver::Graphics::RuntimeSwitch;
    const GuestBlock block(true);
    const GuestBlock buffers(false);
    Sample(device, SetUpTable(device, block), 5, block.Texels(5), "write index: the first dispatch over the table");
    const auto result = CompileForProofs(device, block, buffers);
    const AgcDriver::Graphics::CompiledShader shader{ShaderStage::Compute, &result, 0};
    std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
    for (const bool ahead : {true, false}) {
        AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoReresolveCompareAhead, !ahead);
        const std::string what = ahead ? "a write index proof that compares ahead" : "a write index proof with the compare ahead off";
        AgcDriver::GuestMemory::BumpCollectEpoch();
        const auto resources = std::make_shared<AgcDriver::Graphics::ShaderResources>(device.graphicsContext(), shader);
        Require(resources->Reusable(), "image table large: the build for " + what + " is not reusable");
        std::uint64_t accepted = 0, looked = 0, compared = 0, used = 0;
        for (int round = 0; round < 6 && accepted == 0u; ++round) {
            AgcDriver::GuestMemory::BumpCollectEpoch();
            const auto index = AgcDriver::Graphics::WriteIndexOutcomesCounted();
            const auto before = AgcDriver::Graphics::ImageTableReuses();
            Require(resources->Revalidate(shader), "image table large: " + what + " did not prove an unchanged table current");
            const auto after = AgcDriver::Graphics::ImageTableReuses();
            const auto indexed = AgcDriver::Graphics::WriteIndexOutcomesCounted();
            accepted = indexed.accepted - index.accepted;
            looked = indexed.compared - index.compared;
            compared = after.precompared - before.precompared;
            used = after.precompareUsed - before.precompareUsed;
        }
        std::printf("image table large: %s: %llu textures looked up again, %llu compared ahead, %llu used\n", what.c_str(), static_cast<unsigned long long>(looked), static_cast<unsigned long long>(compared), static_cast<unsigned long long>(used));
        Require(accepted == 1u && looked == Records, "image table large: " + what + " did not look every unwatched texture up again through the write index");
        const auto expected = ahead ? Records : 0u;
        Require(compared == expected && used == expected, "image table large: " + what + (ahead ? " did not compare its textures ahead and use the results" : " compared ahead"));
        Fill(block, 51, ahead ? 0.375f : 0.125f);
        AgcDriver::GuestMemory::BumpCollectEpoch();
        Require(!resources->Revalidate(shader), "image table large: " + what + " kept a table with a texture the CPU wrote");
    }
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoReresolveCompareAhead, false);
}

void Run(AgcDriver::VulkanDevice& device, bool parallel, bool loose, bool skip) {
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoParallelTableCompare, !parallel);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableCompareSkip, !skip);
    const std::string mode = std::string(loose ? "outside the write watch" : "inside the write watch") + (parallel ? ", parallel compare" : ", sequential compare") + (skip ? ", lookups skipped on a proof" : ", no skipped lookups");
    std::printf("image table large: %s\n", mode.c_str());
    GuestBlock block(loose);
    const auto result = SetUpTable(device, block);

    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto first = Sample(device, result, 5, block.Texels(5), "the first dispatch over the table");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto second = Sample(device, result, 9, block.Texels(9), "the same table in the next epoch");
    if (!parallel) Require(first.used == 0u && second.used == 0u, "image table large: a parallel compare was used with the switch off");
    if (parallel && loose) Require(second.compared != 0u && second.used != 0u, "image table large: the next epoch's build over unwatched memory did not compare its entries ahead and use the results");
    Require(first.skipped == 0u && second.skipped == 0u, "image table large: a build that resolved the table skipped lookups");

    const bool skipping = parallel && loose && skip;
    const auto again = Sample(device, result, 11, block.Texels(11), "the same table in the same epoch");
    if (skipping) Require(again.compared != 0u && again.skipped >= again.compared / 2u && again.used == 0u, "image table large: the reused table did not skip the lookups its compares proved");
    else Require(again.skipped == 0u, "image table large: lookups were skipped with the skip off, the compare off or the memory watched");

    if (loose) {
        Fill(block, 21, 0.625f);
        const auto stale = Sample(device, result, 21, block.Texels(21), "an entry the CPU wrote in the same epoch");
        if (skipping) Require(stale.skipped + 1u == again.skipped, "image table large: the skip did not leave exactly the written entry to a full lookup");
        const auto renewed = Sample(device, result, 22, block.Texels(22), "the table again after the same-epoch write");
        if (skipping) Require(renewed.skipped == again.skipped, "image table large: the written entry was not skipped again after its lookup");
        Sample(device, result, 21, block.Texels(21), "the written entry once more");
    }

    Fill(block, 33, 0.75f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto written = Sample(device, result, 33, block.Texels(33), "an entry the CPU wrote since the last build");
    if (parallel && loose) Require(written.used != 0u, "image table large: the build after a CPU write did not use its compares");
    Sample(device, result, 35, block.Texels(35), "the table again after the write");

    const std::uint32_t moved = Records;
    SetRecord(block, 41, moved);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto changed = Compile(device, block);
    Sample(device, changed, 41, block.Texels(moved), "a table with one record pointed elsewhere");

    Fill(block, 43, 0.5f);
    Fill(block, 47, 0.5f);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, changed, 43, block.Texels(43), "a table after two entries were written");
    Sample(device, changed, 47, block.Texels(47), "the other written entry");
    Prove(device, block, parallel, loose, parallel && loose && skip, 51);
}

void RunBaseLevel(AgcDriver::VulkanDevice& device) {
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoParallelTableCompare, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableCompareSkip, false);
    std::puts("image table large: unwatched entries viewed from their second level");
    GuestBlock block(true);
    static_cast<void>(SetUpTable(device, block));
    for (std::uint32_t record = 0; record < Records; ++record) {
        auto* words = block.Table() + static_cast<std::size_t>(record) * (Stride / 4u);
        words[7] |= SecondLevelOnly;
        words[9] |= TwoLevels;
    }
    const auto result = Compile(device, block, Srt.data(), Keys.data(), FullTableCode);
    const auto sample = [&](std::uint32_t record, const std::string& what) {
        std::array<float, Width> level{};
        for (std::uint32_t x = 0; x < Width; ++x) level[x] = block.Texels(record)[x / 2u];
        return Sample(device, result, record, level.data(), what, FullTableCode);
    };
    AgcDriver::GuestMemory::BumpCollectEpoch();
    sample(5, "the first dispatch over second levels");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    sample(9, "the second levels in the next epoch");
    const auto again = sample(11, "the second levels in the same epoch");
    Require(again.compared != 0u && again.skipped >= again.compared / 2u && again.used == 0u, "image table large: a reused table of base-level textures did not skip the lookups its compares proved");
    Fill(block, 21, 0.625f);
    const auto stale = sample(21, "a second level the CPU wrote in the same epoch");
    Require(stale.skipped + 1u == again.skipped, "image table large: a write to a second level did not leave exactly its entry to a full lookup");
}

Step SampleOnQueue(AgcDriver::VulkanDevice& device, const ShaderRecompiler::RecompileResult& result, std::uint32_t record, const float* expected, const std::string& what) {
    Step step{};
    std::exception_ptr failure;
    std::thread queue([&] {
        try {
            AgcDriver::GuestMemory::BumpCollectEpoch();
            step = Sample(device, result, record, expected, what);
        } catch (...) {
            failure = std::current_exception();
        }
    });
    queue.join();
    if (failure) std::rethrow_exception(failure);
    return step;
}

void RunMixed(AgcDriver::VulkanDevice& device, bool skip) {
    constexpr std::uint32_t Watched = 64u;
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoParallelTableCompare, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableCompareSkip, !skip);
    std::printf("image table large: watched and unwatched entries in one table used from other queues, %s\n", skip ? "lookups skipped on a proof" : "no skipped lookups");
    GuestBlock block(true, Watched);
    const auto result = SetUpTable(device, block);

    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, 100, block.Texels(100), "the first dispatch over the mixed table");
    const auto shared = SampleOnQueue(device, result, 101, block.Texels(101), "the mixed table on another queue");
    Require(shared.compared != 0u, "image table large: another queue did not compare the unwatched entries of the mixed table");
    if (skip) Require(shared.skipped == shared.compared && shared.used == 0u, "image table large: another queue did not skip the lookups its own compares proved");
    else Require(shared.skipped == 0u && shared.used != 0u, "image table large: another queue skipped lookups with the skip off");

    Fill(block, 200, 0.625f);
    const auto unwatched = SampleOnQueue(device, result, 200, block.Texels(200), "an unwatched entry the CPU wrote before another queue");
    if (skip) Require(unwatched.skipped + 1u == shared.skipped, "image table large: another queue did not leave exactly the written entry to a full lookup");

    Fill(block, 7, 0.75f);
    const auto watched = SampleOnQueue(device, result, 7, block.Texels(7), "a watched entry the CPU wrote before another queue");
    Require(watched.skipped == 0u, "image table large: a table was reused after the CPU wrote one of its watched entries");
    if (!skip) return;

    const auto settled = SampleOnQueue(device, result, 102, block.Texels(102), "the rebuilt mixed table on another queue");
    Require(settled.skipped == shared.skipped, "image table large: the rebuilt mixed table did not skip its unwatched entries");
    auto* elsewhere = AllocateLoose(PageBytes);
    Require(elsewhere != nullptr, "image table large: cannot allocate memory outside the table");
    GuestAllocations::Mutation().Add(elsewhere, PageBytes, true, true, true);
    const auto disjoint = SampleOnQueue(device, result, 103, block.Texels(103), "the mixed table after a mapping change elsewhere");
    auto* page = reinterpret_cast<std::uint8_t*>(AddressOf(block.Texels(Records / 2u)) / PageBytes * PageBytes);
    GuestAllocations::Mutation().Add(page, PageBytes, true, true, true);
    const auto remapped = SampleOnQueue(device, result, 104, block.Texels(104), "the mixed table after a mapping change over an unwatched entry");
    GuestAllocations::Mutation().Remove(page);
    GuestAllocations::Mutation().Remove(elsewhere);
    ReleaseLoose(elsewhere, PageBytes);
    Require(disjoint.skipped == settled.skipped, "image table large: a mapping change outside the table stopped the skip");
    Require(remapped.skipped == 0u, "image table large: a lookup was skipped after a mapping change over its entry");
}

std::uint64_t MoveAddress = 0;
std::uint64_t MoveBytes = 0;
bool MoveUnranged = false;
bool MoveFired = false;

void MoveDuringPass() {
    MoveFired = true;
    if (MoveUnranged) AgcDriver::Graphics::StorageTexture::BumpPendingSerial();
    else if (MoveBytes != 0) AgcDriver::Graphics::StorageTexture::BumpPendingSerial(MoveAddress, MoveBytes);
}

void PendingMoveRun(AgcDriver::VulkanDevice& device, bool skip) {
    using AgcDriver::Graphics::RuntimeSwitch;
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoParallelTableCompare, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoTableCompareSkip, !skip);
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPendingRangeProof, false);
    std::printf("image table large: pending registry moves between the compare ahead and the lookups, %s\n", skip ? "lookups skipped on a proof" : "compare results used");
    GuestBlock block(true);
    for (std::uint32_t texture = 0; texture < Records + Spare; ++texture) Fill(block, texture, 0.25f);
    for (std::uint32_t texture = 0; texture < Records; ++texture) {
        SetRecord(block, texture, texture);
        Keys[texture] = texture;
    }
    const auto srt = Buffer(block.Table(), Records * Stride);
    const auto keys = Buffer(Keys.data(), Records * static_cast<std::uint32_t>(sizeof(std::uint32_t)));
    std::copy(srt.begin(), srt.end(), Srt.begin());
    std::copy(keys.begin(), keys.end(), Srt.begin() + 4);
    const auto output = Buffer(Output.data(), static_cast<std::uint32_t>(sizeof(Output)));
    std::copy(output.begin(), output.end(), Srt.begin() + 8);
    const auto result = Compile(device, block);
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, 5, block.Texels(5), "pending moves: the first dispatch over the table");
    if (skip) {
        AgcDriver::GuestMemory::BumpCollectEpoch();
        Sample(device, result, 7, block.Texels(7), "pending moves: the next epoch's dispatch over the table");
    }
    const auto kept = [&](const Step& measured) { return skip ? measured.skipped : measured.used; };
    std::uint32_t record = 9;
    const auto step = [&](const std::string& what, std::uint64_t address, std::uint64_t bytes, bool unranged) {
        MoveAddress = address;
        MoveBytes = bytes;
        MoveUnranged = unranged;
        MoveFired = false;
        if (!skip) AgcDriver::GuestMemory::BumpCollectEpoch();
        AgcDriver::Graphics::SetPrecompareHookForTest(&MoveDuringPass);
        const auto measured = Sample(device, result, record, block.Texels(record), "pending moves: " + what);
        AgcDriver::Graphics::SetPrecompareHookForTest(nullptr);
        record = record == 9 ? 11 : 9;
        Require(MoveFired, "image table large: pending moves: the compare ahead never ran for " + what);
        return measured;
    };
    const auto baseline = step("no move", 0, 0, false);
    Require(baseline.compared >= Records / 2u && kept(baseline) >= Records / 2u, "image table large: pending moves: the table build did not compare ahead and use most entries");
    const auto outside = step("a move far from every texture", AddressOf(Output.data()), sizeof(Output), false);
    Require(kept(outside) == kept(baseline), "image table large: pending moves: a move far from the table dropped compare results");
    const std::uint32_t target = 400;
    const auto begin = AddressOf(block.Texels(target));
    const auto exact = step("a move over exactly one texture", begin, TextureBytes, false);
    Require(kept(exact) + 1u == kept(baseline), "image table large: pending moves: a move over exactly one texture did not drop exactly that texture's result");
    const auto inside = step("a move of one byte inside one texture", begin + TextureBytes / 2u, 1, false);
    Require(kept(inside) + 1u == kept(baseline), "image table large: pending moves: a one-byte move inside a texture did not drop its result");
    const auto straddle = step("a move over the last byte of one texture and the first of the next", begin + TextureBytes - 1u, 2, false);
    Require(kept(straddle) + 2u == kept(baseline), "image table large: pending moves: a move over two neighbouring bytes did not drop exactly the two textures");
    const auto wide = step("an unranged move", 0, 0, true);
    Require(kept(wide) == 0u, "image table large: pending moves: an unranged move kept compare results");
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPendingRangeProof, true);
    const auto killed = step("a move far from every texture with the range proof off", AddressOf(Output.data()), sizeof(Output), false);
    Require(kept(killed) == 0u, "image table large: pending moves: with the switch off a move kept compare results");
    const auto quiet = step("no move with the range proof off", 0, 0, false);
    Require(kept(quiet) == kept(baseline), "image table large: pending moves: with the switch off results were dropped although nothing moved");
    AgcDriver::Graphics::RuntimeSwitches::Assign(RuntimeSwitch::NoPendingRangeProof, false);
}

float* RewatchTexels = nullptr;
std::uint64_t RewatchBegin = 0;

void WriteAndRewatch() {
    std::fill(RewatchTexels, RewatchTexels + Width * Height, 0.875f);
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> block{{{RewatchBegin, RewatchBegin + PageBytes}}};
    AgcDriver::GuestMemory::Rewatch(block);
}

void RewatchRun(AgcDriver::VulkanDevice& device) {
    if (!AgcDriver::GuestMemory::RewatchSupported()) {
        std::puts("image table large: memory never returns to the write watch here, the rewatched case is skipped");
        return;
    }
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoParallelTableCompare, false);
    AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableCompareSkip, true);
    constexpr std::uint32_t record = 400;
    constexpr std::uint32_t inBlock = 2u * PageBytes / TextureBytes;
    const GuestBlock block(true, inBlock);
    SetUpTable(device, block);
    RewatchBegin = AddressOf(block.Texels(0));
    RewatchTexels = block.Texels(0) + (PageBytes - TextureBytes / 2u) / sizeof(float);
    std::fill(RewatchTexels, RewatchTexels + Width * Height, 0.125f);
    const auto image = Image(RewatchTexels);
    std::copy(image.begin(), image.end(), block.Table() + static_cast<std::size_t>(record) * (Stride / 4u) + 4);
    const auto result = Compile(device, block);
    AgcDriver::GuestMemory::Unwatch(RewatchBegin, PageBytes);
    Require(!AgcDriver::GuestMemory::Watched(AddressOf(RewatchTexels), TextureBytes) && AgcDriver::GuestMemory::UntrackedHint(AddressOf(RewatchTexels), TextureBytes) == 0, "image table large: rewatch: the texture over a watched and an unwatched block is watched or has an untracked hint");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, record, RewatchTexels, "rewatch: the first dispatch over the table");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    const auto quiet = Sample(device, result, 11, block.Texels(11), "rewatch: the next epoch's dispatch");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    AgcDriver::Graphics::SetPrecompareHookForTest(&WriteAndRewatch);
    const auto rewatched = Sample(device, result, 13, block.Texels(13), "rewatch: a CPU write and a return to the write watch between the compare ahead and the lookups");
    AgcDriver::Graphics::SetPrecompareHookForTest(nullptr);
    Require(AgcDriver::GuestMemory::Watched(AddressOf(RewatchTexels), TextureBytes), "image table large: rewatch: the texture did not return to the write watch");
    AgcDriver::GuestMemory::BumpCollectEpoch();
    Sample(device, result, record, RewatchTexels, "rewatch: the written texture in the next epoch");
    Require(rewatched.used < quiet.used && rewatched.used == Records - inBlock - 1u, "image table large: rewatch: the lookups did not drop exactly the compares of the textures in the rewatched block");
}

}

int main(int argc, char** argv) {
    try {
        const bool indexed = argc > 1 && std::strcmp(argv[1], "--index") == 0;
        if (argc > 1 && !indexed) Records = static_cast<std::uint32_t>(std::strtoul(argv[1], nullptr, 10));
        Require(Records >= 512u && Records <= MaxRecords, "image table large: the record count is outside 512 to " + std::to_string(MaxRecords));
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        if (!AgcDriver::GuestMemory::WriteWatched()) {
            std::puts("guest memory has no write watch: the large image table test is skipped");
            return VulkanTestSkipped;
        }
        if (indexed) {
            ProveIndexed(*device);
            std::puts("image table large tests passed");
            return 0;
        }
        for (const bool loose : {false, true}) {
            Run(*device, true, loose, true);
            Run(*device, true, loose, false);
            Run(*device, false, loose, true);
        }
        RunBaseLevel(*device);
        RunMixed(*device, true);
        RunMixed(*device, false);
        PendingMoveRun(*device, false);
        PendingMoveRun(*device, true);
        RewatchRun(*device);
        AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoParallelTableCompare, false);
        AgcDriver::Graphics::RuntimeSwitches::Assign(AgcDriver::Graphics::RuntimeSwitch::NoTableCompareSkip, false);
        ProveHinted(*device);
        std::puts("image table large tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
