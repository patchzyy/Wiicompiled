// NAS and SSL handling for the Wii U build. The PC build terminates the game's SSL sessions
// with mbed TLS, which this build does not carry, so SSL requests fail and online play is
// unavailable. Plain sockets still work.
#include "hle/net/network_internal.h"

namespace NetworkHle {

void ClearSslSessionsForSocket(uint32_t) {}

NasSslWriteAction PreparePlainNasTcpWrite(WiiSocket&, const uint8_t*, uint32_t, std::vector<uint8_t>&) {
    return NasSslWriteAction::PassThrough;
}

int32_t HandleSslIoctlv(uint32_t, const std::vector<IoVector>&, const std::vector<IoVector>&) {
    return -1;
}

} // namespace NetworkHle
