#include "recomp_mod_loader.h"
#include "hle_stubs.h"

#include "console_identity.h"
#include "game_info.h"
#include "guest_function_imports.h"
#include "memory.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "sc_serial_contract.h"
#include "sc_settings.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace {

const uint8_t* ReadRegionEntry(uint32_t address, uint32_t size) {
    return Memory::Contains(address, size) ? Memory::GetPointer(address, size) : nullptr;
}

} // namespace

extern "C" void SCCheckStatus_HLE(CpuContext* ctx)
{
    // the sdk parses sysconf on the first poll after the nand callbacks finish.
    GUEST_NEXT(SCCheckStatus)(ctx);
    if (ctx->gpr[3] == 1) {
        OS_HLE_ProcessAlarmsDeferred(8);
    }
}
REGISTER_NATIVE_WRAPPER_AS(SCCheckStatus, SCCheckStatus_HLE);

// SCGetAspectRatio()
// Returns: 0 = 4:3, 1 = 16:9
extern "C" uint32_t SCGetAspectRatio_HLE()
{
    // keep the guest console fixed while each renderer keeps its local display settings.
    if (RuntimeConfigFile::NetplayRequested()) return 1u;
    return RuntimeConfigFile::WidescreenEnabled(true) ? 1u : 0u;
}

PPC_NATIVE_OVERRIDE(SCGetAspectRatio, SCGetAspectRatio_HLE, uint32_t, (), ());

extern "C" uint32_t SCGetEuRgb60Mode_HLE()
{
    return RuntimeSc::EuRgb60Mode(kGame.RegionLetter());
}

PPC_NATIVE_OVERRIDE(SCGetEuRgb60Mode, SCGetEuRgb60Mode_HLE, uint32_t, (), ());

// Expose the selected emulated NAND identity through the SDK SC APIs.

extern "C" uint32_t SCGetProductArea_HLE()
{
    const auto table = GUEST_ADDRESS(SC::sProductAreaTable);
    const auto& area = RuntimeConsoleIdentity::Current().area;
    if (!IsGuestSymbolKnown(table)) return RuntimeSc::kProductArea.WithoutTable(area);
    return RuntimeSc::kProductArea.Lookup(table, area, ReadRegionEntry);
}

PPC_NATIVE_OVERRIDE(SCGetProductArea, SCGetProductArea_HLE, uint32_t, (), ());

extern "C" uint32_t SCGetProductCode_HLE()
{
    // Original SC storage for the six-byte CODE value.
    const uint32_t kProductCodeAddress = GUEST_ADDRESS(SC::sProductCode);
    const std::string& productCode = RuntimeConsoleIdentity::Current().productCode;
    const size_t size = productCode.size() + 1;
    if (!Memory::Contains(kProductCodeAddress, size)) {
        return 0;
    }
    std::memcpy(Memory::GetPointer(kProductCodeAddress, size),
                productCode.c_str(), size);
    RecompMod::ValidateExecutableRange(kProductCodeAddress, size);
    return kProductCodeAddress;
}

PPC_NATIVE_OVERRIDE(SCGetProductCode, SCGetProductCode_HLE, uint32_t, (), ());

extern "C" uint32_t SCGetProductSN_HLE(uint32_t serialAddress)
{
    const std::string& serial = RuntimeConsoleIdentity::Current().serial;
    return RuntimeScSerial::Write(serial, serialAddress,
        [](uint32_t address, size_t size) { return Memory::Contains(address, size); },
        [](uint32_t address, uint32_t value) { Memory::Write32(address, value); });
}

PPC_NATIVE_OVERRIDE(SCGetProductSN, SCGetProductSN_HLE, uint32_t, (uint32_t serialAddress), (serialAddress));

extern "C" uint32_t SCGetProductGameRegion_HLE()
{
    const auto table = GUEST_ADDRESS(SC::sProductGameRegionTable);
    const auto& region = RuntimeConsoleIdentity::Current().gameRegion;
    if (!IsGuestSymbolKnown(table)) return RuntimeSc::kProductGameRegion.WithoutTable(region);
    return RuntimeSc::kProductGameRegion.Lookup(table, region, ReadRegionEntry);
}

PPC_NATIVE_OVERRIDE(SCGetProductGameRegion, SCGetProductGameRegion_HLE, uint32_t, (), ());

// report channels as installed so games skip the system installer.
extern "C" uint32_t OS__IsTitleInstalled(uint32_t titleIdHi, uint32_t titleIdLo)
{
    RT_LOGF(RT_TAG_HLE, "CINS: OSIsTitleInstalled(0x%08X%08X) -> 1 (stubbed as installed)\n",
            titleIdHi, titleIdLo);
    return 1; // Always report installed
}

PPC_NATIVE_OVERRIDE(OSIsTitleInstalled, OS__IsTitleInstalled, uint32_t, (uint32_t titleIdHi, uint32_t titleIdLo), (titleIdHi, titleIdLo));

extern "C" int32_t OS__CheckInstall(uint32_t channels, uint32_t blocks, uint32_t inodes, uint32_t answer)
{
    RT_LOGF(RT_TAG_HLE, "OS__CheckInstall(channels=%u, blocks=%u, inodes=%u) -> success (stubbed)\n",
            channels, blocks, inodes);
    return RuntimeSc::ReportInstallSpace(answer, Memory::Write32);
}

PPC_NATIVE_OVERRIDE(OSCheckInstall, OS__CheckInstall, int32_t,
    (uint32_t channels, uint32_t blocks, uint32_t inodes, uint32_t answer),
    (channels, blocks, inodes, answer));
