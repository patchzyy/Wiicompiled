// NAND/ISFS HLE: the IOS_* device layer.
//
// Shared state and helpers live in nand_internal.h.

#include "nand_internal.h"
#include "dvd.h"
#include "es_view.h"
#include "nand_file.h"
#include "nand_usage.h"
#include "sdio_slot.h"

#include "disc_info.h"
#include "discord_presence.h"
#include "isa/big_endian.h"
#include "netplay_clock.h"
#include "replay.h"
#include "runtime_log.h"

#include <array>
#include <span>

extern "C" void OSSleepThread_HLE(CpuContext* ctx);

// ============================================================================
// SHA device handles
// ============================================================================

struct ShaHandle {
    CryptoPP::SHA1 hash;
    uint64_t byteCount = 0;

    void Restart() {
        hash.Restart();
        byteCount = 0;
    }
};

static std::map<int32_t, ShaHandle> g_shaHandles;
static int32_t g_nextShaFd = 0x10001;
static std::mutex g_shaMutex;

static int32_t AllocateShaFd() {
    std::lock_guard<std::mutex> lock(g_shaMutex);
    const int32_t fd = g_nextShaFd++;
    g_shaHandles.try_emplace(fd);
    return fd;
}

static ShaHandle* GetShaHandle(int32_t fd) {
    auto it = g_shaHandles.find(fd);
    if (it == g_shaHandles.end()) {
        return nullptr;
    }
    return &it->second;
}

static void CloseShaFd(int32_t fd) {
    std::lock_guard<std::mutex> lock(g_shaMutex);
    g_shaHandles.erase(fd);
}

struct ISFSFileStats {
    uint32_t length;    // File size in bytes
    uint32_t position;  // Current file position
};

// ============================================================================
// Device identifiers and ioctl commands
// ============================================================================

// Special FD for /dev/fs (the ISFS device)
static constexpr int32_t ISFS_DEV_FD = 1;
static constexpr int32_t DI_DEV_FD = 2;
static constexpr int32_t ES_DEV_FD = 3;
static constexpr int32_t DOLPHIN_DEV_FD = 4;
static constexpr int32_t SDIO_DEV_FD = 7; // bluetooth owns 5
// opens but does nothing, like dolphin's stub
static constexpr int32_t STUB_DEV_FD = 6;
static constexpr int32_t IOS_NO_ENTRY = -6;
static constexpr int32_t ES_EINVAL = -1017;
static constexpr uint32_t ES_IOCTL_GETDEVICEID = 0x07;
static constexpr uint32_t ES_IOCTL_GETCONTENTCOUNT = 0x10;
static constexpr uint32_t ES_IOCTL_GETCONTENTS = 0x11;
static constexpr uint32_t ES_IOCTL_GETTICKETVIEWCOUNT = 0x12;
static constexpr uint32_t ES_IOCTL_GETTICKETVIEWS = 0x13;
static constexpr uint32_t ES_IOCTL_GETTMDVIEWSIZE = 0x14;
static constexpr uint32_t ES_IOCTL_GETTMDVIEW = 0x15;
static constexpr uint32_t ES_IOCTL_GETCONSUMPTION = 0x16;
static constexpr uint32_t ES_IOCTL_DIGETTMDVIEWSIZE = 0x19;
static constexpr uint32_t ES_IOCTL_DIGETTMDVIEW = 0x1A;
static constexpr uint32_t ES_IOCTL_DIGETTICKETVIEW = 0x1B;
static constexpr uint32_t ES_IOCTL_GETDATADIR = 0x1D;
static constexpr uint32_t ES_IOCTL_GETDEVICECERT = 0x1E;
static constexpr uint32_t ES_IOCTL_GETTITLEID = 0x20;
static constexpr uint32_t ES_IOCTL_SIGN = 0x30;
static constexpr uint32_t ES_IOCTL_GETSTOREDTMDSIZE = 0x34;
static constexpr uint32_t ES_IOCTL_GETSTOREDTMD = 0x35;
static constexpr uint32_t ES_IOCTL_DIGETTMDSIZE = 0x39;
static constexpr uint32_t ES_IOCTL_DIGETTMD = 0x3A;
static constexpr uint32_t DOLPHIN_IOCTL_GET_ELAPSED_TIME = 0x01;
static constexpr uint32_t DOLPHIN_IOCTL_GET_VERSION = 0x02;
static constexpr uint32_t DOLPHIN_IOCTL_GET_SPEED_LIMIT = 0x03;
static constexpr uint32_t DOLPHIN_IOCTL_SET_SPEED_LIMIT = 0x04;
static constexpr uint32_t DOLPHIN_IOCTL_GET_CPU_SPEED = 0x05;
static constexpr uint32_t DOLPHIN_IOCTL_GET_REAL_PRODUCT_CODE = 0x06;
static constexpr uint32_t DOLPHIN_IOCTL_DISCORD_SET_CLIENT = 0x07;
static constexpr uint32_t DOLPHIN_IOCTL_DISCORD_SET_PRESENCE = 0x08;
static constexpr uint32_t DOLPHIN_IOCTL_DISCORD_RESET = 0x09;
static constexpr uint32_t DOLPHIN_IOCTL_GET_SYSTEM_TIME = 0x0A;
// WiiCompiled-only Discord invite commands, far above Dolphin's range. Pulsar only sends them after
// GET_VERSION reported this device, so real Dolphin never sees them.
static constexpr uint32_t WIICOMPILED_IOCTL_DISCORD_SET_JOIN = 0x100;
static constexpr uint32_t WIICOMPILED_IOCTL_DISCORD_TAKE_JOIN = 0x101;
static constexpr uint32_t SHA_IOCTL_INIT = 0;
static constexpr uint32_t SHA_IOCTL_UPDATE = 1;
static constexpr uint32_t SHA_IOCTL_FINAL = 2;

static std::string ReadGuestCString(uint32_t address, size_t maxLength = 1024) {
    std::string text;
    if (address == 0) {
        return text;
    }

    for (size_t i = 0; i < maxLength; ++i) {
        const uint32_t current = address + static_cast<uint32_t>(i);
        if (!Memory::Contains(current, 1)) {
            break;
        }
        const char ch = static_cast<char>(Memory::Read8(current));
        if (ch == '\0') {
            break;
        }
        text.push_back(ch);
    }
    return text;
}
static constexpr uint32_t SHA_CONTEXT_SIZE = 0x1c;
static constexpr uint32_t SHA_DIGEST_SIZE = 0x14;

// Same guest layout as the /dev/net ioctlv descriptors; see runtime_parse_helpers.h.
using IosVector = RuntimeHle::IoVector;
using RuntimeHle::ReadIoVector;

static IosVector ReadIosVector(uint32_t vectorPtr, uint32_t index) {
    return ReadIoVector(vectorPtr, index);
}

static bool WriteGuestBytes(uint32_t address, uint32_t size, const uint8_t* data, size_t dataSize) {
    if (address == 0 || size < dataSize || !Memory::Contains(address, dataSize)) {
        return false;
    }
    uint8_t* out = Memory::GetPointer(address, dataSize);
    std::memcpy(out, data, dataSize);
    RecompMod::ValidateExecutableRange(address, dataSize);
    return true;
}

static bool IsValidGuestRange(uint32_t address, uint32_t size) {
    return size == 0 || (address != 0 && Memory::Contains(address, size));
}

using DolphinClock = std::chrono::steady_clock;
// Dolphin starts this clock when the emulation device is constructed, not on its first ioctl.
static const DolphinClock::time_point g_dolphinElapsedStart = DolphinClock::now();

static uint32_t DolphinElapsedMilliseconds() {
    if (const auto ticks = Netplay::Clock::Read()) {
        return static_cast<uint32_t>((ticks - Netplay::Clock::kEpoch) / Netplay::Clock::kMillisecond);
    }
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(DolphinClock::now() - g_dolphinElapsedStart).count());
}

static int32_t HandleDolphinIoctlv(uint32_t cmd, uint32_t numIn, uint32_t numOut, uint32_t vectorPtr) {
    if (vectorPtr != 0 && !Memory::Contains(vectorPtr, static_cast<size_t>(numIn + numOut) * 8u)) {
        return ISFS_EINVAL;
    }

    // Every /dev/dolphin command answers through exactly one output vector.
    // `minimumSize` 0 means the case validates the buffer itself (WriteGuestBytes).
    const auto singleOut = [&](uint32_t minimumSize, IosVector& out) -> bool {
        if (numOut != 1 || vectorPtr == 0) {
            return false;
        }
        out = ReadIosVector(vectorPtr, numIn);
        return minimumSize == 0 ||
               (out.size >= minimumSize && Memory::Contains(out.address, minimumSize));
    };

    IosVector out;
    switch (cmd) {
        case DOLPHIN_IOCTL_GET_ELAPSED_TIME: {
            if (!singleOut(4u, out)) {
                return ISFS_EINVAL;
            }
            Memory::Write32(out.address, DolphinElapsedMilliseconds());
            return ISFS_OK;
        }

        case DOLPHIN_IOCTL_GET_VERSION: {
            if (!singleOut(0u, out)) {
                return ISFS_EINVAL;
            }
            static constexpr char kVersion[] = "WiiCompiled-DolphinDevice";
            if (!WriteGuestBytes(out.address, out.size,
                                 reinterpret_cast<const uint8_t*>(kVersion), sizeof(kVersion))) {
                return ISFS_EINVAL;
            }
            return ISFS_OK;
        }

        case DOLPHIN_IOCTL_GET_SPEED_LIMIT:
        case DOLPHIN_IOCTL_GET_CPU_SPEED: {
            if (!singleOut(4u, out)) {
                return ISFS_EINVAL;
            }
            Memory::Write32(out.address, cmd == DOLPHIN_IOCTL_GET_SPEED_LIMIT ? 100u : 729000000u);
            return ISFS_OK;
        }

        case DOLPHIN_IOCTL_GET_REAL_PRODUCT_CODE: {
            if (!singleOut(0u, out)) {
                return ISFS_EINVAL;
            }
            char productCode[8] = {};
            uint32_t discId = Memory::Contains(0x80000000u, 4u) ? Memory::Read32(0x80000000u) : kGame.Code();
            productCode[0] = static_cast<char>((discId >> 24) & 0xffu);
            productCode[1] = static_cast<char>((discId >> 16) & 0xffu);
            productCode[2] = static_cast<char>((discId >> 8) & 0xffu);
            productCode[3] = static_cast<char>(discId & 0xffu);
            productCode[4] = '0';
            productCode[5] = '1';
            if (!WriteGuestBytes(out.address, out.size,
                                 reinterpret_cast<const uint8_t*>(productCode), sizeof(productCode))) {
                return ISFS_EINVAL;
            }
            return ISFS_OK;
        }

        case DOLPHIN_IOCTL_SET_SPEED_LIMIT:
            return ISFS_OK;

        case DOLPHIN_IOCTL_DISCORD_SET_CLIENT: {
            if (numIn != 1 || numOut != 0 || vectorPtr == 0) {
                return ISFS_EINVAL;
            }
            const IosVector client = ReadIosVector(vectorPtr, 0);
            if (!IsValidGuestRange(client.address, client.size)) {
                return ISFS_EINVAL;
            }
            if (RuntimeConfigFile::DiscordPresenceEnabled()) {
                DiscordPresence::SetClient(ReadGuestCString(client.address, client.size));
            }
            return ISFS_OK;
        }

        case DOLPHIN_IOCTL_DISCORD_SET_PRESENCE: {
            if (numIn != 10 || numOut != 0 || vectorPtr == 0) {
                return ISFS_EINVAL;
            }
            std::array<IosVector, 10> values{};
            for (uint32_t index = 0; index < values.size(); ++index) {
                values[index] = ReadIosVector(vectorPtr, index);
                if (!IsValidGuestRange(values[index].address, values[index].size)) {
                    return ISFS_EINVAL;
                }
            }
            if (RuntimeConfigFile::DiscordPresenceEnabled()) {
                DiscordPresence::Activity activity;
                activity.details = ReadGuestCString(values[0].address, values[0].size);
                activity.state = ReadGuestCString(values[1].address, values[1].size);
                activity.largeImageKey = ReadGuestCString(values[2].address, values[2].size);
                activity.largeImageText = ReadGuestCString(values[3].address, values[3].size);
                activity.smallImageKey = ReadGuestCString(values[4].address, values[4].size);
                activity.smallImageText = ReadGuestCString(values[5].address, values[5].size);
                if (values[6].size >= 8 && Memory::Contains(values[6].address, 8)) {
                    activity.startTimestamp = static_cast<int64_t>(
                        (static_cast<uint64_t>(Memory::Read32(values[6].address)) << 32) |
                        Memory::Read32(values[6].address + 4));
                }
                if (values[7].size >= 8 && Memory::Contains(values[7].address, 8)) {
                    activity.endTimestamp = static_cast<int64_t>(
                        (static_cast<uint64_t>(Memory::Read32(values[7].address)) << 32) |
                        Memory::Read32(values[7].address + 4));
                }
                if (values[8].size >= 4) {
                    activity.partySize = Memory::Read32(values[8].address);
                }
                if (values[9].size >= 4) {
                    activity.partyMax = Memory::Read32(values[9].address);
                }
                DiscordPresence::SetActivity(std::move(activity));
            }
            return ISFS_OK;
        }

        case DOLPHIN_IOCTL_DISCORD_RESET:
            if (numIn != 0 || numOut != 0) {
                return ISFS_EINVAL;
            }
            if (RuntimeConfigFile::DiscordPresenceEnabled()) {
                DiscordPresence::Reset();
            }
            return ISFS_OK;

        case WIICOMPILED_IOCTL_DISCORD_SET_JOIN: {
            // in: party id, join secret (an empty secret withdraws the invite)
            if (numIn != 2 || numOut != 0 || vectorPtr == 0) {
                return ISFS_EINVAL;
            }
            const IosVector partyId = ReadIosVector(vectorPtr, 0);
            const IosVector secret = ReadIosVector(vectorPtr, 1);
            if (!IsValidGuestRange(partyId.address, partyId.size) || !IsValidGuestRange(secret.address, secret.size)) {
                return ISFS_EINVAL;
            }
            if (RuntimeConfigFile::DiscordPresenceEnabled()) {
                DiscordPresence::JoinInfo join;
                join.partyId = ReadGuestCString(partyId.address, partyId.size);
                join.secret = ReadGuestCString(secret.address, secret.size);
                DiscordPresence::SetJoin(std::move(join));
            }
            return ISFS_OK;
        }

        case WIICOMPILED_IOCTL_DISCORD_TAKE_JOIN: {
            // in: u32 milliseconds the boot query may wait; out: NUL-terminated accepted secret or ""
            if (numIn != 1 || !singleOut(1u, out)) {
                return ISFS_EINVAL;
            }
            const IosVector wait = ReadIosVector(vectorPtr, 0);
            if (wait.size < 4 || !Memory::Contains(wait.address, 4)) {
                return ISFS_EINVAL;
            }
            std::string secret;
            if (RuntimeConfigFile::DiscordPresenceEnabled()) {
                secret = DiscordPresence::TakeJoinSecret(std::min<uint32_t>(Memory::Read32(wait.address), 10000u));
            }
            if (secret.size() >= out.size) {
                RT_LOG(RT_TAG_RUNTIME) << "Dropping a Discord invite secret too long for the guest buffer" << std::endl;
                secret.clear();
            }
            if (!WriteGuestBytes(out.address, out.size, reinterpret_cast<const uint8_t*>(secret.c_str()),
                                 secret.size() + 1)) {
                return ISFS_EINVAL;
            }
            return ISFS_OK;
        }

        case DOLPHIN_IOCTL_GET_SYSTEM_TIME: {
            if (!singleOut(8u, out)) {
                return ISFS_EINVAL;
            }
            const int64_t hostNow = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const uint64_t value = static_cast<uint64_t>(Replay::UnixMilliseconds().value_or(hostNow));
            Memory::Write32(out.address, static_cast<uint32_t>(value >> 32));
            Memory::Write32(out.address + 4u, static_cast<uint32_t>(value));
            return ISFS_OK;
        }

        default:
            LogNandWarning("IOS_Ioctlv", "/dev/dolphin unsupported cmd=%u", cmd);
            return ISFS_EINVAL;
    }
}

static bool WriteShaOutputs(const ShaHandle& handle, const IosVector& context, const IosVector& hash) {
    CryptoPP::SHA1 snapshot = handle.hash;
    std::array<uint8_t, CryptoPP::SHA1::DIGESTSIZE> digest{};
    snapshot.Final(digest.data());
    if (!WriteGuestBytes(hash.address, hash.size, digest.data(), digest.size())) {
        return false;
    }

    if (context.address != 0 && context.size >= SHA_CONTEXT_SIZE && Memory::Contains(context.address, SHA_CONTEXT_SIZE)) {
        Memory::Write32(context.address + 0x00, 0x67452301u);
        Memory::Write32(context.address + 0x04, 0xEFCDAB89u);
        Memory::Write32(context.address + 0x08, 0x98BADCFEu);
        Memory::Write32(context.address + 0x0c, 0x10325476u);
        Memory::Write32(context.address + 0x10, 0xC3D2E1F0u);
        const uint64_t bitCount = handle.byteCount * 8u;
        Memory::Write32(context.address + 0x14, static_cast<uint32_t>(bitCount >> 32));
        Memory::Write32(context.address + 0x18, static_cast<uint32_t>(bitCount));
    }

    return true;
}

static int32_t HandleShaIoctlv(int32_t fd, uint32_t cmd, uint32_t numIn, uint32_t numOut, uint32_t vectorPtr) {
    if (!vectorPtr || !Memory::Contains(vectorPtr, static_cast<size_t>(numIn + numOut) * 8u)) {
        return ISFS_EINVAL;
    }
    if (numIn != 1 || numOut != 2) {
        LogNandWarning("IOS_Ioctlv", "/dev/sha unsupported vector shape cmd=%u numIn=%u numOut=%u",
                cmd, numIn, numOut);
        return ISFS_EINVAL;
    }

    ShaHandle* handle = GetShaHandle(fd);
    if (!handle) {
        return ISFS_EINVAL;
    }

    const IosVector input = ReadIosVector(vectorPtr, 0);
    const IosVector context = ReadIosVector(vectorPtr, 1);
    const IosVector hash = ReadIosVector(vectorPtr, 2);
    if (!IsValidGuestRange(input.address, input.size) ||
        context.size < SHA_CONTEXT_SIZE || hash.size < SHA_DIGEST_SIZE ||
        !IsValidGuestRange(context.address, SHA_CONTEXT_SIZE) ||
        !IsValidGuestRange(hash.address, SHA_DIGEST_SIZE)) {
        LogNandWarning("IOS_Ioctlv",
                "/dev/sha invalid buffers cmd=%u in=0x%08X/%u ctx=0x%08X/%u hash=0x%08X/%u",
                cmd, input.address, input.size, context.address, context.size, hash.address, hash.size);
        return ISFS_EINVAL;
    }

    if (cmd == SHA_IOCTL_INIT) {
        handle->Restart();
    } else if (cmd != SHA_IOCTL_UPDATE && cmd != SHA_IOCTL_FINAL) {
        LogNandWarning("IOS_Ioctlv", "/dev/sha unsupported cmd=%u", cmd);
        return ISFS_EINVAL;
    }

    if (input.size != 0) {
        const uint8_t* bytes = Memory::GetPointer(input.address, input.size);
        handle->hash.Update(bytes, input.size);
        handle->byteCount += input.size;
    }

    if (!WriteShaOutputs(*handle, context, hash)) {
        return ISFS_EINVAL;
    }

    if (cmd == SHA_IOCTL_FINAL) {
        handle->Restart();
    }
    return ISFS_OK;
}

extern "C" int32_t NAND_IOS_Open_HLE(uint32_t pathPtr, uint32_t mode) {
    const std::string pathStorage = ReadGuestCString(pathPtr);
    const char* path = pathPtr == 0 ? nullptr : pathStorage.c_str();
    
    if (!path) {
        LogNandError("IOS_Open", "null path");
        return ISFS_EINVAL;
    }
    
    // Handle special device paths
    if (std::strncmp(path, "/dev/", 5) == 0) {
        // kd and dolphin can also expose host clocks, even with sockets disabled.
        if (RuntimeConfigFile::NetplayRequested() &&
            (pathStorage.starts_with("/dev/net/") || pathStorage == "/dev/dolphin")) {
            return IOS_NO_ENTRY;
        }
        if (std::strcmp(path, "/dev/fs") == 0) {
            CreateDirectoryPath(GetNandBasePath() / CurrentNandDataDir().substr(1));
            for (const char* name : {"tmp", "sys", "ticket", "shared1", "shared2", "import", "meta", "wfs"}) {
                CreateDirectoryPath(GetNandBasePath() / name);
            }
            return ISFS_DEV_FD;
        }
        if (std::strcmp(path, "/dev/di") == 0) {
            Dvd::EnsureDiscIndex();
            return DI_DEV_FD;
        }
        if (std::strcmp(path, "/dev/sdio/slot0") == 0 || std::strcmp(path, "/dev/sdio/slot1") == 0) {
            return SDIO_DEV_FD;
        }
        if (std::strcmp(path, "/dev/usb/oh1") == 0) {
            return STUB_DEV_FD;
        }
        if (std::strcmp(path, "/dev/es") == 0) {
            return ES_DEV_FD;
        }
        if (std::strcmp(path, "/dev/sha") == 0) {
            const int32_t fd = AllocateShaFd();
            return fd;
        }
        if (const int32_t netFd = Network_HLE_OpenDevice(path, mode)) {
            return netFd;
        }
        if (const int32_t btFd = Bluetooth_HLE_OpenDevice(path)) {
            return btFd;
        }
        if (std::strcmp(path, "/dev/dolphin") == 0) {
            return DOLPHIN_DEV_FD;
        }
        LogNandWarning("IOS_Open", "unknown device '%s' mode=%u", path, mode);
        return IOS_NO_ENTRY;
    }
    
    if (pathStorage.size() >= 64 || !Memory::Contains(pathPtr, pathStorage.size() + 1)) return ISFS_EINVAL;
    if (path[0] != '/') return IOS_NO_ENTRY;
    mode &= 3;
    const std::filesystem::path hostPath = TranslateNandPath(path);
    if (hostPath.empty()) {
        LogNandError("IOS_Open", "FAILED to translate path '%s'", path);
        return ISFS_EINVAL;
    }

    if (const auto result = NandCheckSystemSaveRead("IOS_Open", hostPath, mode, true))
        return *result;
    
    // Seed FaceLib resources before the existence check so every open mode can
    // still find them on a fresh managed NAND.
    if (!PathExists(hostPath) && IsFaceLibResourcePath(path)) {
        SeedFaceLibResource(hostPath);
    }

    if (IsDirectory(hostPath)) return ISFS_EINVAL;
    const int32_t fd = OpenFd(hostPath, mode, NandFile::OpenKind::Ios);
    if (fd == NAND_RESULT_NOEXISTS) return ISFS_ENOENT;
    if (fd == NAND_RESULT_OPENFD) return ISFS_EFDOPEN;
    return fd < 0 ? ISFS_EACCESS : fd;
}
PPC_NATIVE_OVERRIDE(IOS_Open, NAND_IOS_Open_HLE, int32_t, (uint32_t pathPtr, uint32_t mode), (pathPtr, mode));

extern "C" int32_t NAND_IOS_Close_HLE(uint32_t fd) {
    if (fd == ISFS_DEV_FD || fd == DI_DEV_FD || fd == ES_DEV_FD || fd == DOLPHIN_DEV_FD ||
        fd == SDIO_DEV_FD || fd == STUB_DEV_FD) {
        return ISFS_OK;
    }
    if (GetShaHandle(static_cast<int32_t>(fd))) {
        CloseShaFd(static_cast<int32_t>(fd));
        return ISFS_OK;
    }
    if (Network_HLE_IsFd(fd)) {
        return Network_HLE_Close(fd);
    }
    if (Bluetooth_HLE_IsFd(fd)) {
        return Bluetooth_HLE_Close(fd);
    }
    
    const int32_t result = CommitAndCloseFd("IOS_Close", fd);
    if (result == NAND_RESULT_INVALID) return ISFS_EINVAL;
    return result == NAND_RESULT_OK ? ISFS_OK : ISFS_EIO;
}
PPC_NATIVE_OVERRIDE(IOS_Close, NAND_IOS_Close_HLE, int32_t, (uint32_t fd), (fd));

extern "C" int32_t NAND_IOS_Read_HLE(uint32_t fd, uint32_t bufferPtr, uint32_t length) {
    std::lock_guard<std::mutex> lock(g_fdMutex);
    auto* handle = GetHandle(fd);
    if (!handle || !handle->file) {
        LogNandError("IOS_Read", "invalid fd=%d", fd);
        return ISFS_EINVAL;
    }
    
    if (!IsValidGuestRange(bufferPtr, length)) {
        LogNandError("IOS_Read", "invalid buffer 0x%08X length=%u", bufferPtr, length);
        return ISFS_EINVAL;
    }
    MemoryInline::OpenHeldPages(bufferPtr, length, true);
    auto* buffer = length ? Memory::GetPointer(bufferPtr, length) : nullptr;
    const auto result = NandFile::Read(handle->file, handle->mode, buffer, length);
    if (length) RecompMod::ValidateExecutableRange(bufferPtr, length);
    return result.value_or(ISFS_EACCESS);
}
PPC_NATIVE_OVERRIDE(IOS_Read, NAND_IOS_Read_HLE, int32_t, (uint32_t fd, uint32_t bufferPtr, uint32_t length), (fd, bufferPtr, length));

extern "C" int32_t NAND_IOS_Write_HLE(uint32_t fd, uint32_t bufferPtr, uint32_t length) {
    std::lock_guard<std::mutex> lock(g_fdMutex);
    auto* handle = GetHandle(fd);
    if (!handle || !handle->file) {
        LogNandError("IOS_Write", "invalid fd=%d", fd);
        return ISFS_EINVAL;
    }
    
    if (!IsValidGuestRange(bufferPtr, length)) {
        LogNandError("IOS_Write", "invalid buffer 0x%08X length=%u", bufferPtr, length);
        return ISFS_EINVAL;
    }
    MemoryInline::OpenHeldPages(bufferPtr, length, false);
    const auto* buffer = length ? Memory::GetPointer(bufferPtr, length) : nullptr;
    return NandFile::Write(*handle, buffer, length).value_or(ISFS_EACCESS);
}
PPC_NATIVE_OVERRIDE(IOS_Write, NAND_IOS_Write_HLE, int32_t, (uint32_t fd, uint32_t bufferPtr, uint32_t length), (fd, bufferPtr, length));

extern "C" int32_t NAND_IOS_Seek_HLE(uint32_t fd, int32_t offset, int32_t whence) {
    std::lock_guard<std::mutex> lock(g_fdMutex);
    auto* handle = GetHandle(fd);
    if (!handle || !handle->file) {
        LogNandError("IOS_Seek", "invalid fd=%d", fd);
        return ISFS_EINVAL;
    }
    
    const auto extent = NandProbeFileExtent(handle->file);
    const auto target = NandFile::SeekTarget(extent.position, extent.size, offset, whence);
    if (!target) return ISFS_EINVAL;
    if (std::fseek(handle->file, *target, SEEK_SET) != 0) return ISFS_EIO;
    return *target;
}
PPC_NATIVE_OVERRIDE(IOS_Seek, NAND_IOS_Seek_HLE, int32_t, (uint32_t fd, int32_t offset, int32_t whence), (fd, offset, whence));

// ============================================================================
// IOS_Ioctl HLE - Handles filesystem commands
// ============================================================================

// ISFS Ioctl commands
enum ISFSCommand {
    ISFS_IOCTL_FORMAT = 1,
    ISFS_IOCTL_GETSTATS = 2,
    ISFS_IOCTL_CREATEDIR = 3,
    ISFS_IOCTL_READDIR = 4,
    ISFS_IOCTL_SETATTR = 5,
    ISFS_IOCTL_GETATTR = 6,
    ISFS_IOCTL_DELETE = 7,
    ISFS_IOCTL_RENAME = 8,
    ISFS_IOCTL_CREATEFILE = 9,
    ISFS_IOCTL_SETFILEVERCTRL = 10,
    ISFS_IOCTL_GETFILESTATS = 11,
    ISFS_IOCTL_GETUSAGE = 12,
    ISFS_IOCTL_SHUTDOWN = 13,
};

static const char* ReadIsfsPath(uint32_t address, uint32_t length, uint32_t offset = 0) {
    if (!address || length < offset + 64 || !Memory::Contains(address, offset + 64)) return nullptr;
    const auto* path = reinterpret_cast<const char*>(Memory::GetPointer(address + offset, 64));
    if (!std::memchr(path, '\0', 64) || !NandFile::ValidIsfsPath(path)) return nullptr;
    return path;
}

static int32_t IsfsResult(int32_t nandResult) {
    switch (nandResult) {
        case NAND_RESULT_OK: return ISFS_OK;
        case NAND_RESULT_INVALID: return ISFS_EINVAL;
        case NAND_RESULT_EXISTS: return ISFS_EEXIST;
        case NAND_RESULT_NOEXISTS: return ISFS_ENOENT;
        case NAND_RESULT_OPENFD: return ISFS_EFDOPEN;
        case NAND_RESULT_MAXDEPTH: return ISFS_ENAMELEN;
        default: return ISFS_EUNKNOWN;
    }
}

static std::filesystem::path IsfsPath(uint32_t address, uint32_t length, uint32_t offset = 0) {
    return TranslateNandPath(ReadIsfsPath(address, length, offset));
}

extern "C" int32_t NAND_IOS_Ioctl_HLE(
    uint32_t fd,
    uint32_t cmd,
    uint32_t inBufPtr, uint32_t inLen,
    uint32_t outBufPtr, uint32_t outLen)
{

    if (fd == STUB_DEV_FD) return ISFS_OK;
    if (fd == SDIO_DEV_FD) return EmptySdSlot::Ioctl(cmd, inBufPtr, inLen, outBufPtr, outLen);
    if (fd == DI_DEV_FD) {
        return Dvd::Ioctl(cmd, inBufPtr, inLen, outBufPtr, outLen);
    }
    if (Network_HLE_IsFd(fd)) {
        return Network_HLE_Ioctl(fd, cmd, inBufPtr, inLen, outBufPtr, outLen);
    }

    if (GetShaHandle(static_cast<int32_t>(fd))) {
        LogNandWarning("IOS_Ioctl", "/dev/sha does not support scalar ioctl cmd=%u", cmd);
        return ISFS_EINVAL;
    }
    if (Bluetooth_HLE_IsFd(fd)) {
        LogNandWarning("IOS_Ioctl", "/dev/usb/oh1 does not support scalar ioctl cmd=%u", cmd);
        return -4;
    }
    if (fd == DOLPHIN_DEV_FD) {
        LogNandWarning("IOS_Ioctl", "/dev/dolphin does not support scalar ioctl cmd=%u", cmd);
        return ISFS_EINVAL;
    }
    
    // Handle /dev/fs ISFS commands
    if (fd == ISFS_DEV_FD) {
        switch (cmd) {
            case ISFS_IOCTL_FORMAT:
                return ISFS_EACCESS;
            case ISFS_IOCTL_SHUTDOWN:
                NandCommit::WaitForPendingCommits();
                return ISFS_OK;
            case ISFS_IOCTL_SETFILEVERCTRL:
                return inBufPtr && inLen >= 0x4a && Memory::Contains(inBufPtr, 0x4a) ? ISFS_OK : ISFS_EINVAL;
            case ISFS_IOCTL_CREATEDIR:
            case ISFS_IOCTL_CREATEFILE:
            case ISFS_IOCTL_SETATTR: {
                if (!inBufPtr || inLen < 0x4a || !Memory::Contains(inBufPtr, 0x4a)) return ISFS_EINVAL;
                const auto* path = ReadIsfsPath(inBufPtr, inLen, 6);
                if (!path) return ISFS_EINVAL;
                if (cmd == ISFS_IOCTL_SETATTR) {
                    const auto hostPath = TranslateNandPath(path);
                    if (hostPath.empty()) return ISFS_EINVAL;
                    return PathExists(hostPath) ? ISFS_OK : ISFS_ENOENT;
                }
                return IsfsResult(NandCreateEntry(path, cmd == ISFS_IOCTL_CREATEDIR));
            }

            case ISFS_IOCTL_DELETE: {
                const auto hostPath = IsfsPath(inBufPtr, inLen);
                if (hostPath.empty() || hostPath == GetNandBasePath()) return ISFS_EINVAL;
                if (IsHostPathOpen(hostPath)) return ISFS_EFDOPEN;
                if (NandRemove(hostPath)) return ISFS_OK;
                return ISFS_ENOENT;
            }

            case ISFS_IOCTL_GETATTR: {
                const auto hostPath = IsfsPath(inBufPtr, inLen);
                if (hostPath.empty() || !outBufPtr || outLen < 0x4a || !Memory::Contains(outBufPtr, 0x4a)) {
                    return ISFS_EINVAL;
                }
                if (!PathExists(hostPath)) return ISFS_ENOENT;

                // uid, gid, path, three access modes, then the attribute byte.
                std::array<uint8_t, 0x4a> attributes{};
                attributes[0x46] = attributes[0x47] = attributes[0x48] = 3;
                return WriteGuestBytes(outBufPtr, outLen, attributes.data(), attributes.size()) ? ISFS_OK : ISFS_EINVAL;
            }

            case ISFS_IOCTL_GETFILESTATS: {
                // GETFILESTATS is addressed to a file fd, never to /dev/fs.
                LogNandWarning("IOS_Ioctl", "GETFILESTATS on ISFS device - unexpected");
                return ISFS_EINVAL;
            }
            
            case ISFS_IOCTL_RENAME: {
                if (!inBufPtr || inLen < 0x80 || !Memory::Contains(inBufPtr, 0x80)) return ISFS_EINVAL;
                const auto srcHost = IsfsPath(inBufPtr, inLen);
                const auto dstHost = IsfsPath(inBufPtr, inLen, 0x40);
                if (srcHost.empty() || dstHost.empty() || srcHost == GetNandBasePath() ||
                    dstHost == GetNandBasePath()) return ISFS_EINVAL;
                std::lock_guard<std::mutex> lock(g_fdMutex);
                return IsfsResult(g_fileHandles.Rename(srcHost, dstHost));
            }

            case ISFS_IOCTL_GETSTATS: {
                if (!outBufPtr || outLen < 0x1c || !Memory::Contains(outBufPtr, 0x1c)) return ISFS_EINVAL;
                const auto usage = NandUsage::Measure(TranslateNandPath("/"), true, TranslateNandPath("/tmp"));
                if (!usage) return ISFS_EIO;
                const auto words = usage->Stats();
                for (uint32_t i = 0; i < words.size(); ++i) {
                    Memory::Write32(outBufPtr + i * 4, words[i]);
                }
                return ISFS_OK;
            }

            case ISFS_IOCTL_GETUSAGE:
            case ISFS_IOCTL_READDIR:
                return ISFS_EINVAL; // vector commands

            default:
                LogNandWarning("IOS_Ioctl", "unknown ISFS cmd=%u", cmd);
                return ISFS_EINVAL;
        }
    }
    
    if (cmd != ISFS_IOCTL_GETFILESTATS || !outBufPtr || outLen < 8 || !Memory::Contains(outBufPtr, 8)) {
        return ISFS_EINVAL;
    }
    std::lock_guard<std::mutex> lock(g_fdMutex);
    auto* handle = GetHandle(fd);
    if (!handle || !handle->file) return ISFS_EINVAL;
    const NandFileExtent extent = NandProbeFileExtent(handle->file);
    if (extent.size < 0) return ISFS_EIO;
    Memory::Write32(outBufPtr, static_cast<uint32_t>(extent.size));
    Memory::Write32(outBufPtr + 4, static_cast<uint32_t>(extent.position));
    return ISFS_OK;
}

// The stack frame a guest thread parks on while a deferred network ioctl runs.
// `newStack` is always oldStack - kFrameSize, even when the frame could not be
// built, because the sleep path installs it unconditionally.
struct IosWaitFrame {
    bool valid = false;
    uint32_t oldStack = 0;
    uint32_t newStack = 0;
    uint32_t waitQueue = 0;
};

static IosWaitFrame InitializeIosWaitQueueFrame(CpuContext* ctx) {
    constexpr uint32_t kFrameSize = 0x40u;
    constexpr uint32_t kWaitQueueOffset = 0x30u;

    IosWaitFrame frame;
    frame.oldStack = ctx->gpr[1];
    frame.newStack = frame.oldStack - kFrameSize;
    if (frame.oldStack < kFrameSize || !Memory::Contains(frame.newStack, kFrameSize)) {
        return frame;
    }
    // Preserve the PPC linkage area and the required r3-r10 outgoing-argument
    // save area. The queue lives in local storage beyond sp+0x28 so a guest
    // switch callback cannot legally spill over it while this thread sleeps.
    Memory::Write32(frame.newStack, frame.oldStack);
    Memory::Write32(frame.newStack + 4u, 0);
    Memory::Write32(frame.newStack + kWaitQueueOffset, 0);
    Memory::Write32(frame.newStack + kWaitQueueOffset + 4u, 0);
    frame.waitQueue = frame.newStack + kWaitQueueOffset;
    frame.valid = true;
    return frame;
}

static void FinishDeferredIosWait(CpuContext* ctx, uint32_t oldStack, uint64_t token) {
    int32_t result = -101;
    if (!Network_HLE_TakeSyncResult(token, &result)) {
        RT_LOGF(RT_TAG_NAND,
                     "deferred network waiter resumed without result token=%llu\n",
                     static_cast<unsigned long long>(token));
    }
    ctx->gpr[1] = oldStack;
    ctx->gpr[3] = static_cast<uint32_t>(result);
}

// IOS_Ioctl and IOS_Ioctlv park a network request the same way: build the wait
// frame, hand its queue to the network layer, and either sleep on it or take the
// immediate answer. True when the request was handled here.
template <typename StartSync>
static bool TryDeferredNetworkIosSync(CpuContext* ctx, StartSync&& startSync) {
    const IosWaitFrame frame = InitializeIosWaitQueueFrame(ctx);
    const auto deferred = startSync(frame.valid ? frame.waitQueue : 0u);
    if (deferred.disposition == NetworkDeferredContract::StartDisposition::Started) {
        ctx->gpr[1] = frame.newStack;
        ctx->gpr[3] = frame.waitQueue;
        OSSleepThread_HLE(ctx);
        FinishDeferredIosWait(ctx, frame.oldStack, deferred.token);
        return true;
    }
    if (deferred.disposition == NetworkDeferredContract::StartDisposition::ImmediateResult) {
        ctx->gpr[3] = static_cast<uint32_t>(deferred.result);
        return true;
    }
    return false;
}

extern "C" void NAND_IOS_Ioctl_Entry_HLE(CpuContext* ctx) {
    const uint32_t fd = ctx->gpr[3];
    const uint32_t cmd = ctx->gpr[4];
    const uint32_t inBufPtr = ctx->gpr[5];
    const uint32_t inLen = ctx->gpr[6];
    const uint32_t outBufPtr = ctx->gpr[7];
    const uint32_t outLen = ctx->gpr[8];

    if (Network_HLE_IsFd(fd)) {
        const bool handled = TryDeferredNetworkIosSync(ctx, [&](uint32_t waitQueue) {
            return Network_HLE_StartIoctlSync(fd, cmd, inBufPtr, inLen, outBufPtr, outLen, waitQueue);
        });
        if (handled) {
            return;
        }
    }

    ctx->gpr[3] = static_cast<uint32_t>(
        NAND_IOS_Ioctl_HLE(fd, cmd, inBufPtr, inLen, outBufPtr, outLen));
}
PPC_NATIVE_OVERRIDE_VOID(IOS_Ioctl, NAND_IOS_Ioctl_Entry_HLE, (CpuContext* ctx), (ctx));

// ============================================================================
// IOS_Ioctlv HLE - Vector Ioctl for complex ISFS operations
// ============================================================================

static int32_t HandleIsfsReadDir(uint32_t numIn, uint32_t numOut, uint32_t vectorPtr) {
    const bool countOnly = (numIn == 1 && numOut == 1);
    if (!countOnly && !(numIn == 2 && numOut == 2)) {
        LogNandWarning("IOS_Ioctlv", "READDIR unsupported vector shape numIn=%u numOut=%u",
                numIn, numOut);
        return ISFS_EINVAL;
    }

    const IosVector pathVec = ReadIosVector(vectorPtr, 0);
    if (pathVec.size != 64) return ISFS_EINVAL;
    const IosVector countOut = ReadIosVector(vectorPtr, countOnly ? 1 : 3);
    if (!countOut.address || countOut.size != 4 || !Memory::Contains(countOut.address, 4))
        return ISFS_EINVAL;

    constexpr uint32_t kEntryWindow = NandUsage::kMaxNameLength + 1;
    IosVector namesOut{};
    uint32_t maxCount = 0;
    if (!countOnly) {
        const IosVector maxVec = ReadIosVector(vectorPtr, 1);
        namesOut = ReadIosVector(vectorPtr, 2);
        if (!maxVec.address || maxVec.size != 4 || !Memory::Contains(maxVec.address, 4) ||
            !IsValidGuestRange(namesOut.address, namesOut.size)) return ISFS_EINVAL;
        maxCount = Memory::Read32(maxVec.address);
        if (uint64_t{maxCount} * kEntryWindow != namesOut.size) return ISFS_EINVAL;
        // ios echoes the requested count even when the directory lookup fails.
        Memory::Write32(countOut.address, maxCount);
    }

    const auto hostPath = IsfsPath(pathVec.address, pathVec.size);
    if (hostPath.empty()) return ISFS_EINVAL;
    if (!IsDirectory(hostPath)) {
        return PathExists(hostPath) ? ISFS_EINVAL : ISFS_ENOENT;
    }

    const auto names = NandUsage::ReadDirectory(hostPath, hostPath == GetNandBasePath());
    if (!names) return ISFS_EIO;

    if (!namesOut.address) {
        Memory::Write32(countOut.address, static_cast<uint32_t>(names->size()));
        return ISFS_OK;
    }

    uint32_t cursor = 0;
    uint32_t written = 0;
    for (const std::string& name : *names) {
        if (written >= maxCount || cursor + kEntryWindow > namesOut.size) {
            break;
        }
        uint8_t* out = Memory::GetPointer(namesOut.address + cursor, kEntryWindow);
        std::memset(out, 0, kEntryWindow);
        std::memcpy(out, name.data(), name.size());
        cursor += static_cast<uint32_t>(name.size()) + 1;
        ++written;
    }
    Memory::Write32(countOut.address, written);
    return ISFS_OK;
}

static bool HasBytes(IosVector vec, size_t size) {
    return vec.size >= size && vec.address != 0 && Memory::Contains(vec.address, size);
}

static int32_t WriteEsCount(IosVector out, uint32_t count) {
    if (out.size != 4 || !HasBytes(out, 4)) {
        return ES_EINVAL;
    }
    Memory::Write32(out.address, count);
    return ISFS_OK;
}

static int32_t WriteTicketView(IosVector out, std::span<const uint8_t> ticket) {
    if (ticket.size() != 0x2a4) {
        return ISFS_ENOENT;
    }
    const auto view = EsMetadata::TicketView(ticket.data());
    return WriteGuestBytes(out.address, out.size, view.data(), view.size()) ? ISFS_OK : ES_EINVAL;
}

static int32_t WriteTmdView(IosVector out, uint32_t capacity, const EsMetadata::TmdView& view) {
    if (capacity != out.size || !HasBytes(out, view.Size())) return ES_EINVAL;
    // stage the view since a supplied tmd and output buffer may overlap.
    const auto bytes = view.Bytes();
    return WriteGuestBytes(out.address, out.size, bytes.data(), bytes.size()) ? ISFS_OK : ES_EINVAL;
}

static int32_t HandleEsTitleQuery(uint32_t cmd, uint32_t numIn, uint32_t numOut, uint32_t vectorPtr) {
    const bool querySize = cmd == ES_IOCTL_GETCONTENTCOUNT || cmd == ES_IOCTL_GETTICKETVIEWCOUNT ||
                           cmd == ES_IOCTL_GETTMDVIEWSIZE || cmd == ES_IOCTL_GETSTOREDTMDSIZE;
    if (numIn != (querySize ? 1u : 2u) || numOut != 1) {
        return ES_EINVAL;
    }
    const auto title = ReadIosVector(vectorPtr, 0);
    const auto out = ReadIosVector(vectorPtr, numIn);
    if (title.size != 8 || !HasBytes(title, 8)) {
        return ES_EINVAL;
    }
    uint32_t capacity = 0;
    if (!querySize) {
        const auto limit = ReadIosVector(vectorPtr, 1);
        if (limit.size != 4 || !HasBytes(limit, 4)) {
            return ES_EINVAL;
        }
        capacity = Memory::Read32(limit.address);
    }

    const bool current = Memory::Read64(title.address) == DiscInfo::TitleId();
    if (cmd == ES_IOCTL_GETTICKETVIEWCOUNT || cmd == ES_IOCTL_GETTICKETVIEWS) {
        const auto ticket = DiscInfo::Ticket();
        const bool available = current && !ticket.empty();
        if (querySize) {
            return WriteEsCount(out, available ? 1 : 0);
        }
        if (!available) {
            return ISFS_ENOENT;
        }
        return capacity ? WriteTicketView(out, ticket) : ES_EINVAL;
    }

    const auto tmd = DiscInfo::Tmd();
    if (!current || tmd.size() < 0x1e4) return ISFS_ENOENT;
    const auto view = EsMetadata::TmdView::Parse(tmd.data(), tmd.size());
    if (!view) return ISFS_ENOENT;
    // the disc's tmd is the active title's installed metadata at launch.
    if (cmd == ES_IOCTL_GETSTOREDTMDSIZE) return WriteEsCount(out, static_cast<uint32_t>(tmd.size()));
    if (cmd == ES_IOCTL_GETSTOREDTMD) {
        if (capacity != out.size || out.size != tmd.size()) return ES_EINVAL;
        return WriteGuestBytes(out.address, out.size, tmd.data(), tmd.size()) ? ISFS_OK : ES_EINVAL;
    }
    if (cmd == ES_IOCTL_GETTMDVIEWSIZE) return WriteEsCount(out, view->Size());
    if (cmd == ES_IOCTL_GETTMDVIEW) return WriteTmdView(out, capacity, *view);

    if (querySize) return WriteEsCount(out, view->count);
    const auto count = view->ContentIdsToWrite(capacity, out.size);
    if (!count || (*count && !HasBytes(out, *count * 4))) return ES_EINVAL;
    for (uint32_t i = 0; i < *count; ++i) {
        Memory::Write32(out.address + i * 4, BigEndian::Read32(view->Content(i)));
    }
    return ISFS_OK;
}

extern "C" int32_t NAND_IOS_Ioctlv_HLE(
    uint32_t fd,
    uint32_t cmd,
    uint32_t numIn,
    uint32_t numOut,
    uint32_t vectorPtr)
{

    if (fd == STUB_DEV_FD) return ISFS_OK;
    if (fd == SDIO_DEV_FD) return EmptySdSlot::Ioctlv(cmd, numIn, numOut, vectorPtr);
    if (fd == DI_DEV_FD) {
        return Dvd::Ioctlv(cmd, numIn, numOut, vectorPtr);
    }
    if (Network_HLE_IsFd(fd)) {
        return Network_HLE_Ioctlv(fd, cmd, numIn, numOut, vectorPtr);
    }
    if (Bluetooth_HLE_IsFd(fd)) {
        return Bluetooth_HLE_Ioctlv(fd, cmd, numIn, numOut, vectorPtr);
    }

    if (GetShaHandle(static_cast<int32_t>(fd))) {
        return HandleShaIoctlv(static_cast<int32_t>(fd), cmd, numIn, numOut, vectorPtr);
    }

    if (fd == DOLPHIN_DEV_FD) {
        if (RuntimeConfigFile::NetplayRequested()) return IOS_NO_ENTRY;
        return HandleDolphinIoctlv(cmd, numIn, numOut, vectorPtr);
    }

    if (fd == ISFS_DEV_FD) {
        if (!vectorPtr || numIn > 2 || numOut > 2 || !Memory::Contains(vectorPtr, (numIn + numOut) * 8u)) {
            return ISFS_EINVAL;
        }
        if (cmd == ISFS_IOCTL_READDIR) {
            return HandleIsfsReadDir(numIn, numOut, vectorPtr);
        }
        if (cmd == ISFS_IOCTL_GETUSAGE && numIn == 1 && numOut == 2) {
            const auto path = ReadIosVector(vectorPtr, 0);
            const auto clusters = ReadIosVector(vectorPtr, 1);
            const auto inodes = ReadIosVector(vectorPtr, 2);
            if (path.size != 64 || clusters.size != 4 || inodes.size != 4 ||
                !HasBytes(clusters, 4) || !HasBytes(inodes, 4)) return ISFS_EINVAL;
            const auto directory = IsfsPath(path.address, path.size);
            if (directory.empty()) return ISFS_EINVAL;
            if (!IsDirectory(directory)) return PathExists(directory) ? ISFS_EINVAL : ISFS_ENOENT;
            const bool root = directory == GetNandBasePath();
            const auto usage = root ? NandUsage::Measure(directory, true, TranslateNandPath("/tmp"))
                                    : NandUsage::Measure(directory, false);
            if (!usage) return ISFS_EIO;
            Memory::Write32(clusters.address, usage->clusters);
            Memory::Write32(inodes.address, usage->inodes);
            return ISFS_OK;
        }
        return ISFS_EINVAL;
    }

    if (fd == ES_DEV_FD) {
        if (!vectorPtr || !Memory::Contains(vectorPtr, (static_cast<size_t>(numIn) + numOut) * 8u)) {
            return ES_EINVAL;
        }

        switch (cmd) {
            case ES_IOCTL_GETDEVICEID: {
                if (numIn != 0 || numOut != 1) {
                    return ISFS_EINVAL;
                }
                const IosVector out = ReadIosVector(vectorPtr, 0);
                if (!HasBytes(out, 4)) {
                    return ISFS_EINVAL;
                }
                const WiiEsCrypto::Identity& identity = WiiEsCrypto::CurrentIdentity();
                Memory::Write32(out.address, identity.deviceId);
                return ISFS_OK;
            }

            case ES_IOCTL_GETDEVICECERT: {
                if (numIn != 0 || numOut != 1) {
                    return ISFS_EINVAL;
                }
                const IosVector out = ReadIosVector(vectorPtr, 0);
                const auto cert = WiiEsCrypto::GetDeviceCertificate();
                if (!WriteGuestBytes(out.address, out.size, cert.data(), cert.size())) {
                    return ISFS_EINVAL;
                }
                return ISFS_OK;
            }

            case ES_IOCTL_GETCONTENTCOUNT:
            case ES_IOCTL_GETCONTENTS:
            case ES_IOCTL_GETTICKETVIEWCOUNT:
            case ES_IOCTL_GETTICKETVIEWS:
            case ES_IOCTL_GETTMDVIEWSIZE:
            case ES_IOCTL_GETTMDVIEW:
            case ES_IOCTL_GETSTOREDTMDSIZE:
            case ES_IOCTL_GETSTOREDTMD:
                return HandleEsTitleQuery(cmd, numIn, numOut, vectorPtr);

            case ES_IOCTL_GETCONSUMPTION: {
                if (numIn != 1 || numOut != 2 || !HasBytes(ReadIosVector(vectorPtr, 0), 8)) {
                    return ISFS_EINVAL;
                }
                // no play time has been charged to the ticket
                return WriteEsCount(ReadIosVector(vectorPtr, 2), 0);
            }

            case ES_IOCTL_DIGETTMDVIEWSIZE:
            case ES_IOCTL_DIGETTMDVIEW: {
                const bool querySize = cmd == ES_IOCTL_DIGETTMDVIEWSIZE;
                if (numIn != (querySize ? 1u : 2u) || numOut != 1) return ES_EINVAL;
                const auto in = ReadIosVector(vectorPtr, 0);
                auto tmd = DiscInfo::Tmd();
                if (in.size) {
                    if (in.size >= 0x400000 || !HasBytes(in, in.size)) return ES_EINVAL;
                    tmd = {Memory::GetPointer(in.address, in.size), in.size};
                }
                const auto view = EsMetadata::TmdView::Parse(tmd.data(), tmd.size());
                if (!view) return ES_EINVAL;
                const auto out = ReadIosVector(vectorPtr, numIn);
                if (querySize) return WriteEsCount(out, view->Size());
                const auto limit = ReadIosVector(vectorPtr, 1);
                if (limit.size != 4 || !HasBytes(limit, 4)) return ES_EINVAL;
                return WriteTmdView(out, Memory::Read32(limit.address), *view);
            }

            case ES_IOCTL_DIGETTICKETVIEW: {
                if (numIn != 1 || numOut != 1) {
                    return ES_EINVAL;
                }
                const auto in = ReadIosVector(vectorPtr, 0);
                const auto out = ReadIosVector(vectorPtr, 1);
                if (out.size != 0xd8) return ES_EINVAL;
                if (in.size == 0) {
                    if (DiscInfo::Ticket().empty()) return ES_EINVAL;
                    return WriteTicketView(out, DiscInfo::Ticket());
                }
                if (in.size != 0x2a4 || !HasBytes(in, in.size)) {
                    return ES_EINVAL;
                }
                return WriteTicketView(out, {Memory::GetPointer(in.address, in.size), in.size});
            }

            case ES_IOCTL_DIGETTMDSIZE:
            case ES_IOCTL_DIGETTMD: {
                const bool querySize = cmd == ES_IOCTL_DIGETTMDSIZE;
                if (numIn != (querySize ? 0u : 1u) || numOut != 1) {
                    return ES_EINVAL;
                }
                const auto tmd = DiscInfo::Tmd();
                if (tmd.size() < 0x1e4) {
                    return ES_EINVAL;
                }
                const auto out = ReadIosVector(vectorPtr, numIn);
                if (querySize) {
                    return WriteEsCount(out, static_cast<uint32_t>(tmd.size()));
                }
                const auto limit = ReadIosVector(vectorPtr, 0);
                if (limit.size != 4 || !HasBytes(limit, 4) || Memory::Read32(limit.address) != out.size ||
                    !WriteGuestBytes(out.address, out.size, tmd.data(), tmd.size())) {
                    return ES_EINVAL;
                }
                return ISFS_OK;
            }

            case ES_IOCTL_GETDATADIR: {
                if (numIn != 1 || numOut != 1) {
                    return ISFS_EINVAL;
                }
                const IosVector title = ReadIosVector(vectorPtr, 0);
                const IosVector out = ReadIosVector(vectorPtr, 1);
                if (!HasBytes(title, 8)) {
                    return ISFS_EINVAL;
                }
                const std::string path = NandDataDir(Memory::Read64(title.address));
                if (!WriteGuestBytes(out.address, out.size, reinterpret_cast<const uint8_t*>(path.c_str()),
                                     path.size() + 1)) {
                    return ISFS_EINVAL;
                }
                return ISFS_OK;
            }

            case ES_IOCTL_GETTITLEID: {
                if (numIn != 0 || numOut != 1) {
                    return ISFS_EINVAL;
                }
                const IosVector out = ReadIosVector(vectorPtr, 0);
                if (!HasBytes(out, 8)) {
                    return ISFS_EINVAL;
                }
                Memory::Write64(out.address, DiscInfo::TitleId());
                return ISFS_OK;
            }

            case ES_IOCTL_SIGN: {
                if (numIn != 1 || numOut != 2) {
                    return ISFS_EINVAL;
                }
                const IosVector in = ReadIosVector(vectorPtr, 0);
                const IosVector sigOut = ReadIosVector(vectorPtr, 1);
                const IosVector certOut = ReadIosVector(vectorPtr, 2);
                if (in.address == 0 || !Memory::Contains(in.address, in.size)) {
                    return ISFS_EINVAL;
                }
                const uint8_t* input = Memory::GetPointer(in.address, in.size);
                WiiEsCrypto::EcSignature signature{};
                WiiEsCrypto::EccCert cert{};
                WiiEsCrypto::Sign(DiscInfo::TitleId(), input, in.size, signature, cert);
                if (!WriteGuestBytes(sigOut.address, sigOut.size, signature.data(), signature.size()) ||
                    !WriteGuestBytes(certOut.address, certOut.size, cert.data(), cert.size())) {
                    return ISFS_EINVAL;
                }
                return ISFS_OK;
            }

            default:
                LogNandWarning("IOS_Ioctlv", "unsupported /dev/es cmd=%u", cmd);
                return ISFS_EINVAL;
        }
    }
    
    return ISFS_EINVAL;
}

extern "C" void NAND_IOS_Ioctlv_Entry_HLE(CpuContext* ctx) {
    const uint32_t fd = ctx->gpr[3];
    const uint32_t cmd = ctx->gpr[4];
    const uint32_t numIn = ctx->gpr[5];
    const uint32_t numOut = ctx->gpr[6];
    const uint32_t vectorPtr = ctx->gpr[7];

    if (Network_HLE_IsFd(fd)) {
        const bool handled = TryDeferredNetworkIosSync(ctx, [&](uint32_t waitQueue) {
            return Network_HLE_StartIoctlvSync(fd, cmd, numIn, numOut, vectorPtr, waitQueue);
        });
        if (handled) {
            return;
        }
    }

    ctx->gpr[3] = static_cast<uint32_t>(
        NAND_IOS_Ioctlv_HLE(fd, cmd, numIn, numOut, vectorPtr));
}
PPC_NATIVE_OVERRIDE_VOID(IOS_Ioctlv, NAND_IOS_Ioctlv_Entry_HLE, (CpuContext* ctx), (ctx));
