#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "BdaAbi.hpp"
#include "Recompiler.hpp"
#include "../WatchedBlock.hpp"
#include "VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace AgcDriver::DriverDetail {

struct DriverTestAccess {
    static ShaderMemory::PendingWrite QueryPendingWrite(std::uint64_t address, std::size_t bytes, std::span<std::byte> known) {
        return Driver::queryPendingWrite(address, bytes, known);
    }

    static void NoteCopyWriter(std::uint64_t begin, std::uint64_t end, std::span<const std::byte> value, std::uint64_t generation) {
        Driver::Get().noteCopyWriter(1u, begin, end, 0u, value, generation);
    }
};

}

namespace {

using AgcDriver::ShaderMemory;
using AgcDriver::DriverDetail::Driver;
using AgcDriver::DriverDetail::DriverTestAccess;
using AgcDriver::Graphics::Require;

constexpr std::size_t BlockBytes = 0x10000;
constexpr std::size_t TableOffset = 0x1000;
constexpr std::size_t SourceOffset = 0x8000;
constexpr std::size_t RecordsOffset = 0xa000;
constexpr std::size_t LinkOffset = 0xb000;
constexpr std::size_t CopyBytes = 4096;
constexpr std::size_t DescriptorBytes = 32;
constexpr std::uint32_t OldWord = 0x01010101u;
constexpr std::uint32_t NewWord = 0x02020202u;

class GuestBlock {
public:
    GuestBlock() : block(static_cast<std::uint8_t*>(AllocateWatched(BlockBytes, BlockBytes))) {
        if (block == nullptr) return;
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }

    ~GuestBlock() {
        if (block == nullptr) return;
        GuestAllocations::Mutation().Remove(block);
        ReleaseWatched(block, BlockBytes);
    }

    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    bool Valid() const { return block != nullptr; }
    std::uint32_t* Words(std::size_t offset) const { return reinterpret_cast<std::uint32_t*>(block + offset); }
    std::uint64_t Address(std::size_t offset) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block)) + offset; }

private:
    std::uint8_t* block = nullptr;
};

std::array<std::uint32_t, 4> Buffer(std::uint64_t address, std::uint32_t bytes) {
    return {static_cast<std::uint32_t>(address), static_cast<std::uint32_t>((address >> 32u) & 0xffffu), bytes, 0x31016facu};
}

void FillRoot(const GuestBlock& block) {
    const auto keys = Buffer(block.Address(0x100), 32u);
    const auto output = Buffer(block.Address(0x200), 16u);
    const auto records = Buffer(block.Address(RecordsOffset), 4096u);
    const std::array<std::uint64_t, 2> pointers{block.Address(LinkOffset), block.Address(TableOffset)};
    std::copy(keys.begin(), keys.end(), block.Words(0));
    std::copy(output.begin(), output.end(), block.Words(0x10));
    std::copy(records.begin(), records.end(), block.Words(0x30));
    std::memcpy(block.Words(RecordsOffset + 8u), &pointers[0], sizeof(pointers[0]));
    std::memcpy(block.Words(LinkOffset + 0x10u), &pointers[1], sizeof(pointers[1]));
}

std::vector<std::uint32_t> PointerTableCode(std::uint32_t records) {
    return {0xf4080200u, 0xfa000000u, 0xf4080700u, 0xfa000010u, 0xf4080800u, 0xfa000020u, 0x7e200500u, 0x8f108210u, 0xf4200444u, 0x20000000u,
        0x8711ff11u, records - 1u, 0x8f128511u, 0xf40c0900u, 0x24000000u | static_cast<std::uint32_t>(TableOffset), 0xf09c0f08u, 0x01090000u, 0xe0700000u, 0x80070000u, 0xbf810000u};
}

std::vector<std::uint32_t> PointerChainCode() {
    return {0xf4080200u, 0xfa000000u, 0xf4080700u, 0xfa000010u, 0xf4080800u, 0xfa000020u, 0xf4080100u, 0xfa000030u, 0x7e200500u, 0x8f108210u, 0xf4200444u, 0x20000000u, 0x8711ff11u,
        0x000000ffu, 0x8f128411u, 0xf4240b02u, 0x24000008u, 0xf4040b96u, 0xfa000010u, 0xf40c0917u, 0xfa000020u, 0xf09c0f08u, 0x01090000u, 0xe0700000u, 0x80070000u, 0xbf810000u};
}

std::shared_ptr<const ShaderRecompiler::ResourceCapture> Capture(const GuestBlock& block, const std::vector<std::uint32_t>& code, std::uint64_t codeAddress) {
    using namespace ShaderRecompiler;
    static constexpr std::array<std::uint32_t, 4> capabilities{29u, spv::CapabilityInt64, spv::CapabilityPhysicalStorageBufferAddresses, spv::CapabilityStorageBuffer8BitAccess};
    static constexpr std::array<std::string_view, 2> extensions{"SPV_KHR_physical_storage_buffer", "SPV_KHR_8bit_storage"};
    const std::array<std::uint32_t, 2> userData{static_cast<std::uint32_t>(block.Address(0)), static_cast<std::uint32_t>(block.Address(0) >> 32u)};
    RecompileRequest request{};
    request.shader = {ShaderStage::Compute, codeAddress, code, 0, {}};
    request.context.waveSize = 64;
    request.context.userData = userData;
    request.context.compute = ShaderComputeStageInfo{{64u, 1u, 1u}, 0u, {false, false, false}, false, 1u};
    request.target.vulkanVersion = 0x00401000u;
    request.target.spirvVersion = 0x00010300u;
    request.target.subgroupSize = 32u;
    request.target.supportedCapabilities = capabilities;
    request.target.supportedExtensions = extensions;
    request.target.bdaAbiVersion = BdaAbi::Version;
    request.target.fragmentShaderBarycentricEnabled = false;
    request.target.bindlessImages = true;
    request.layout.pushConstantSizeBytes = 128;
    ShaderMemory memory({}, &DriverTestAccess::QueryPendingWrite, nullptr, nullptr, &Driver::QueryPendingSpan);
    return memory.Capture(request);
}

struct RecordedCopy {
    int path = 0;
    std::uint64_t generation = 0;
};

RecordedCopy RecordCopy(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    std::fill_n(block.Words(TableOffset), 2u * CopyBytes / sizeof(std::uint32_t), OldWord);
    std::fill_n(block.Words(SourceOffset), CopyBytes / sizeof(std::uint32_t), NewWord);
    static_cast<void>(AgcDriver::GuestMemory::CollectWritesUncached(block.Address(0), BlockBytes));
    const auto begin = block.Address(TableOffset);
    RecordedCopy copy;
    std::lock_guard lock(AgcDriver::GuestMemory::GpuMutex());
    copy.path = device.CopyBuffer(begin, block.Address(SourceOffset), CopyBytes, 0, std::numeric_limits<std::size_t>::max(), CopyBytes, 1u, 0u, [&](std::span<const std::byte> value, std::uint64_t generation) {
        copy.generation = generation;
        DriverTestAccess::NoteCopyWriter(begin, begin + CopyBytes, value, generation);
    }).path;
    return copy;
}

bool Landed(const GuestBlock& block) {
    const auto* words = block.Words(TableOffset);
    return std::all_of(words, words + CopyBytes / sizeof(std::uint32_t), [](std::uint32_t word) { return word == NewWord; });
}

bool ValueKnown(const GuestBlock& block, const RecordedCopy& copy) {
    static_cast<void>(AgcDriver::GuestMemory::CollectWrites(block.Address(TableOffset), CopyBytes));
    return AgcDriver::GuestMemory::UnchangedSince(block.Address(TableOffset), CopyBytes, copy.generation);
}

int Run(AgcDriver::VulkanDevice& device, const GuestBlock& block) {
    if (const auto path = RecordCopy(device, block).path; path != 1) {
        std::printf("skipped, the copy took path %d instead of the GPU transfer\n", path);
        return VulkanTestSkipped;
    }
    device.WaitIdle();
    struct Case {
        const char* name;
        std::vector<std::uint32_t> code;
        std::uint64_t codeAddress;
    };
    const std::array<Case, 3> cases{{
        {"a table the copy covers in part", PointerTableCode(2u * CopyBytes / DescriptorBytes), 0x31000u},
        {"a table the copy covers whole", PointerTableCode(CopyBytes / DescriptorBytes), 0x32000u},
        {"a descriptor behind a pointer chain", PointerChainCode(), 0x33000u},
    }};
    for (const auto& item : cases) {
        const auto copy = RecordCopy(device, block);
        Require(copy.path == 1, std::string("bindless known write: the copy under ") + item.name + " was not recorded on the GPU");
        if (!ValueKnown(block, copy)) {
            device.WaitIdle();
            std::puts("skipped, the device reports host-imported pages as written, so the driver knows no copied value");
            return VulkanTestSkipped;
        }
        Require(!Landed(block), std::string("bindless known write: the copy under ") + item.name + " landed before the capture");
        Require(Driver::QueryPendingSpan(block.Address(TableOffset), CopyBytes, {}) == ShaderMemory::PendingWrite::KnownValue, std::string("bindless known write: the driver does not know the value of the copy under ") + item.name);
        static_cast<void>(Capture(block, item.code, item.codeAddress));
        const bool landed = Landed(block);
        device.WaitIdle();
        Require(landed, std::string("bindless known write: the capture of ") + item.name + " left the old descriptors in guest memory for the texture service");
    }
    std::puts("bindless known write: a capture lands a recorded copy whose value the driver knows before the texture service reads the table");
    return 0;
}

}

int main() {
    try {
        const auto device = OpenVulkanTestDevice();
        if (!device) return VulkanTestSkipped;
        const GuestBlock block;
        if (!block.Valid()) {
            std::puts("skipped, guest memory is not write-watched here");
            return VulkanTestSkipped;
        }
        FillRoot(block);
        return Run(*device, block);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
