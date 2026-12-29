#include "bluetooth/bt_controller.h"
#include "bluetooth/bt_sdp.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;
using Bluetooth::BdAddr;
using Bluetooth::Controller;
using Bluetooth::LinkState;

int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                              \
        }                                                                              \
    } while (0)

struct FakeHost : Bluetooth::RemoteHost {
    std::array<bool, Bluetooth::kRemoteSlots> attached{};
    std::array<bool, Bluetooth::kRemoteSlots> wake{};
    std::array<std::deque<Bytes>, Bluetooth::kRemoteSlots> input;
    std::vector<std::pair<size_t, Bytes>> output;
    std::array<LinkState, Bluetooth::kRemoteSlots> states{};
    std::array<uint16_t, Bluetooth::kRemoteSlots> sniffSlots{};
    std::vector<size_t> guestDisconnects;
    bool inquiry = false;

    bool IsAttached(size_t slot) const override { return attached[slot]; }
    bool ConsumeWake(size_t slot) override {
        const bool w = wake[slot];
        wake[slot] = false;
        return w;
    }
    bool PopInputReport(size_t slot, Bytes& report) override {
        if (input[slot].empty()) return false;
        report = input[slot].front();
        input[slot].pop_front();
        return true;
    }
    void SendOutputReport(size_t slot, const uint8_t* report, size_t size) override {
        output.emplace_back(slot, Bytes(report, report + size));
    }
    void OnLinkStateChanged(size_t slot, LinkState state) override { states[slot] = state; }
    void OnSniffInterval(size_t slot, uint16_t slots) override { sniffSlots[slot] = slots; }
    void OnGuestDisconnect(size_t slot) override {
        CHECK(states[slot] != LinkState::Down);
        guestDisconnects.push_back(slot);
    }
    void OnGuestInquiry(bool active) override { inquiry = active; }
    const char* DeviceName(size_t) const override { return "Nintendo RVL-CNT-01"; }
};

uint16_t Le16(const Bytes& b, size_t i) {
    return static_cast<uint16_t>(b[i] | (b[i + 1] << 8));
}

void PutLe16(Bytes& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v));
    b.push_back(static_cast<uint8_t>(v >> 8));
}

Bytes Command(uint16_t opcode, Bytes params) {
    Bytes packet;
    PutLe16(packet, opcode);
    packet.push_back(static_cast<uint8_t>(params.size()));
    packet.insert(packet.end(), params.begin(), params.end());
    return packet;
}

struct Guest {
    Controller& controller;
    uint64_t now = 1000;

    std::vector<Bytes> Run(uint16_t opcode, Bytes params = {}) {
        const Bytes packet = Command(opcode, std::move(params));
        controller.ExecuteCommand(packet.data(), packet.size(), now);
        return Events();
    }
    std::vector<Bytes> Page(size_t slot) {
        const auto addr = Controller::RemoteAddress(slot);
        Bytes create(addr.begin(), addr.end());
        create.insert(create.end(), {0x18, 0xCC, 1, 0, 0, 0, 0});
        return Run(0x0405, create);
    }
    std::vector<Bytes> Accept(size_t slot) {
        const auto addr = Controller::RemoteAddress(slot);
        Bytes accept(addr.begin(), addr.end());
        accept.push_back(0);
        return Run(0x0409, accept);
    }
    std::vector<Bytes> Events() {
        std::vector<Bytes> events;
        Bytes event;
        while (controller.PopEvent(event)) events.push_back(event);
        return events;
    }
    std::vector<Bytes> Acl() {
        std::vector<Bytes> packets;
        Bytes packet;
        while (controller.PopAcl(packet)) packets.push_back(packet);
        return packets;
    }
    void Tick() {
        now += 1000;
        controller.Tick(now);
    }
    void SendL2cap(uint16_t handle, uint16_t cid, const Bytes& payload) {
        Bytes packet;
        PutLe16(packet, static_cast<uint16_t>(handle | 0x2000));
        PutLe16(packet, static_cast<uint16_t>(payload.size() + 4));
        PutLe16(packet, static_cast<uint16_t>(payload.size()));
        PutLe16(packet, cid);
        packet.insert(packet.end(), payload.begin(), payload.end());
        controller.ReceiveAcl(packet.data(), packet.size(), now);
    }
    void Signal(uint16_t handle, uint8_t code, uint8_t ident, const Bytes& data) {
        Bytes payload = {code, ident};
        PutLe16(payload, static_cast<uint16_t>(data.size()));
        payload.insert(payload.end(), data.begin(), data.end());
        SendL2cap(handle, 0x0001, payload);
    }
};

bool IsCommandComplete(const Bytes& e, uint16_t opcode) {
    return e.size() >= 6 && e[0] == 0x0E && Le16(e, 3) == opcode && e[5] == 0x00;
}

bool IsCommandStatusOk(const Bytes& e, uint16_t opcode) {
    return e.size() == 6 && e[0] == 0x0F && e[2] == 0x00 && Le16(e, 4) == opcode;
}

// Splits a signalling ACL packet from the remote into (code, ident, data).
struct Signal {
    uint8_t code = 0;
    uint8_t ident = 0;
    Bytes data;
};

std::vector<Signal> Signals(const std::vector<Bytes>& acl) {
    std::vector<Signal> out;
    for (const Bytes& packet : acl) {
        if (packet.size() < 8 || Le16(packet, 6) != 0x0001) continue;
        size_t i = 8;
        while (i + 4 <= packet.size()) {
            Signal s;
            s.code = packet[i];
            s.ident = packet[i + 1];
            const uint16_t length = Le16(packet, i + 2);
            s.data.assign(packet.begin() + static_cast<std::ptrdiff_t>(i + 4),
                          packet.begin() + static_cast<std::ptrdiff_t>(i + 4 + length));
            out.push_back(s);
            i += 4 + length;
        }
    }
    return out;
}

// Opens one HID channel the remote requested and completes both configurations.
uint16_t AcceptRemoteChannel(Guest& guest, uint16_t handle, uint16_t psm, uint16_t guestCid) {
    guest.Events();
    const auto requests = Signals(guest.Acl());
    CHECK(requests.size() == 1);
    if (requests.size() != 1) return 0;
    CHECK(requests[0].code == 0x02 && Le16(requests[0].data, 0) == psm);
    const uint16_t remoteCid = Le16(requests[0].data, 2);
    Bytes rsp;
    PutLe16(rsp, guestCid);
    PutLe16(rsp, remoteCid);
    PutLe16(rsp, 0);
    PutLe16(rsp, 0);
    guest.Signal(handle, 0x03, requests[0].ident, rsp);
    const auto config = Signals(guest.Acl());
    CHECK(config.size() == 1 && config[0].code == 0x04 && Le16(config[0].data, 0) == guestCid);
    Bytes cfg;
    PutLe16(cfg, remoteCid);
    PutLe16(cfg, 0);
    cfg.insert(cfg.end(), {0x01, 0x02, 0xA0, 0x02});
    guest.Signal(handle, 0x04, 0x40, cfg);
    const auto cfgRsp = Signals(guest.Acl());
    CHECK(cfgRsp.size() == 1 && cfgRsp[0].code == 0x05 && cfgRsp[0].ident == 0x40 &&
          Le16(cfgRsp[0].data, 0) == guestCid && Le16(cfgRsp[0].data, 4) == 0);
    Bytes ourCfgRsp;
    PutLe16(ourCfgRsp, remoteCid);
    PutLe16(ourCfgRsp, 0);
    PutLe16(ourCfgRsp, 0);
    if (!config.empty()) guest.Signal(handle, 0x05, config[0].ident, ourCfgRsp);
    return remoteCid;
}

void TestBootAndConnection() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);

    auto e = guest.Run(0x0C03);
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x0C03));
    e = guest.Run(0x1005);
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x1005) && Le16(e[0], 6) == 339 && Le16(e[0], 9) == 10);
    e = guest.Run(0x1009);
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x1009) && e[0][11] == 0xFF);
    e = guest.Run(0x1001);
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x1001) && Le16(e[0], 7) == 0x40A7);
    e = guest.Run(0x1003);
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x1003));
    e = guest.Run(0x0C0D, {0, 0, 0, 0, 0, 0, 1});
    CHECK(e.size() == 2 && e[0][0] == 0x15 && e[0][2] == 4 && IsCommandComplete(e[1], 0x0C0D) &&
          Le16(e[1], 8) == 4);
    Bytes slot0Key;
    if (!e.empty() && e[0].size() >= 25) slot0Key.assign(e[0].begin() + 9, e[0].begin() + 25);
    e = guest.Run(0xFC4F, {0x00});
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0xFC4F));

    // Attached remote, page scan off: nothing yet.
    host.attached[0] = true;
    host.wake[0] = true;
    guest.Tick();
    CHECK(guest.Events().empty());

    e = guest.Run(0x0C1A, {0x02});
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x0C1A));
    guest.Tick();
    e = guest.Events();
    CHECK(e.size() == 1 && e[0][0] == 0x04 && e[0][7] == 0x00);
    const BdAddr addr = Controller::RemoteAddress(0);

    Bytes accept(addr.begin(), addr.end());
    accept.push_back(0x00);
    e = guest.Run(0x0409, accept);
    CHECK(e.size() == 3 && IsCommandStatusOk(e[0], 0x0409) && e[1][0] == 0x12 && e[2][0] == 0x03 &&
          e[2][2] == 0x00 && Le16(e[2], 3) == 0x0100);
    CHECK(host.states[0] == LinkState::Connecting);

    // Authentication with the stored key.
    e = guest.Run(0x0411, {0x00, 0x01});
    CHECK(e.size() == 2 && IsCommandStatusOk(e[0], 0x0411) && e[1][0] == 0x17);
    Bytes reply(addr.begin(), addr.end());
    reply.insert(reply.end(), slot0Key.begin(), slot0Key.end());
    e = guest.Run(0x040B, reply);
    CHECK(e.size() == 2 && IsCommandComplete(e[0], 0x040B) && e[1][0] == 0x06 && e[1][2] == 0x00);

    guest.Tick();
    const uint16_t controlCid = AcceptRemoteChannel(guest, 0x0100, 0x0011, 0x0041);
    CHECK(host.states[0] == LinkState::Connecting);
    guest.Tick();
    const uint16_t interruptCid = AcceptRemoteChannel(guest, 0x0100, 0x0013, 0x0042);
    CHECK(controlCid != 0 && interruptCid != 0);
    CHECK(host.states[0] == LinkState::Ready);

    e = guest.Run(0x0803, {0, 1, 8, 0, 8, 0, 1, 0, 0, 0});
    CHECK(e.size() == 2 && IsCommandStatusOk(e[0], 0x0803) && e[1] == Bytes({0x14, 6, 0, 0, 1, 2, 8, 0}));
    CHECK(host.sniffSlots[0] == 8);
    e = guest.Run(0x0804, {0, 1});
    CHECK(e.size() == 2 && IsCommandStatusOk(e[0], 0x0804) && host.sniffSlots[0] == 0);

    // Input passthrough.
    host.input[0].push_back({0x30, 0x00, 0x08});
    guest.Tick();
    guest.Events();
    auto acl = guest.Acl();
    CHECK(acl.size() == 1);
    if (acl.size() == 1) {
        const Bytes& p = acl[0];
        CHECK(Le16(p, 0) == 0x2100 && Le16(p, 6) == 0x0042 && p[8] == 0xA1 && p[9] == 0x30 && p[11] == 0x08);
    }

    // Output passthrough on the interrupt channel, and a SET_REPORT on control.
    guest.SendL2cap(0x0100, interruptCid, {0xA2, 0x11, 0x10});
    guest.SendL2cap(0x0100, controlCid, {0x52, 0x15, 0x00});
    CHECK(host.output.size() == 2 && host.output[0].second == Bytes({0x11, 0x10}) &&
          host.output[1].second == Bytes({0x15, 0x00}));
    acl = guest.Acl();
    CHECK(acl.size() == 1 && acl[0].size() == 9 && acl[0][8] == 0x00);
    guest.Tick();
    e = guest.Events();
    CHECK(e.size() == 1 && e[0][0] == 0x13 && e[0][2] == 1 && Le16(e[0], 3) == 0x0100 && Le16(e[0], 5) == 2);

    // invalid control requests get an error handshake, never a successful write
    guest.SendL2cap(0x0100, controlCid, {0x51, 0x11, 0x10});
    guest.SendL2cap(0x0100, controlCid, {0x52, 0x11});
    guest.SendL2cap(0x0100, controlCid, Bytes(24, 0x52));
    guest.SendL2cap(0x0100, controlCid, {0xA2, 0x11, 0x10});
    guest.SendL2cap(0x0100, interruptCid, {0xA2, 0x11});
    acl = guest.Acl();
    CHECK(host.output.size() == 2 && acl.size() == 3);
    for (const auto& packet : acl) {
        CHECK(packet.size() == 9 && Le16(packet, 6) == 0x0041 && packet[8] == 0x04);
    }

    // The game drops the remote: a real one powers off.
    host.input[0].push_back({0x30, 0, 0});
    guest.Tick();
    guest.Events();
    CHECK(controller.AclQueued() == 1);
    e = guest.Run(0x0406, {0x00, 0x01, 0x13});
    CHECK(e.size() == 2 && IsCommandStatusOk(e[0], 0x0406) && e[1][0] == 0x05 && e[1][5] == 0x16);
    CHECK(host.guestDisconnects.size() == 1 && host.states[0] == LinkState::Down);
    CHECK(guest.Acl().empty());
    guest.Tick();
    CHECK(guest.Events().empty());
}

void TestLinkPolicy() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    guest.Run(0x080F, {4, 0});
    guest.Run(0x0C1A, {2});
    host.attached[0] = host.wake[0] = true;
    guest.Tick();
    guest.Events();
    const auto addr = Controller::RemoteAddress(0);
    Bytes role(addr.begin(), addr.end());
    role.push_back(1);
    guest.Run(0x0409, role);
    auto checkLink = [&](uint8_t currentRole, uint16_t policy) {
        auto e = guest.Run(0x0809, {0, 1});
        CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x0809) && e[0].size() == 9 && e[0][8] == currentRole);
        e = guest.Run(0x080C, {0, 1});
        CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x080C) && e[0].size() == 10 && Le16(e[0], 8) == policy);
    };
    guest.Run(0x080F, {5, 0});
    checkLink(1, 4);
    guest.Run(0x080D, {0, 1, 1, 0});
    role.back() = 0;
    guest.Run(0x0803, {0, 1, 8, 0, 8, 0, 1, 0, 0, 0});
    auto e = guest.Run(0x080B, role);
    CHECK(e.size() == 1 && e[0][0] == 0x0F && e[0][2] == 0x0C);
    checkLink(1, 1);
    guest.Run(0x0804, {0, 1});
    e = guest.Run(0x080B, role);
    CHECK(e.size() == 2 && IsCommandStatusOk(e[0], 0x080B) && e[1][0] == 0x12);
    checkLink(0, 1);

    guest.Run(0x0406, {0, 1, 0x13});
    e = guest.Run(0x080B, role);
    CHECK(e.size() == 1 && e[0][0] == 0x0F && e[0][2] == 2);
    Bytes page(addr.begin(), addr.end());
    page.insert(page.end(), {0x18, 0xCC, 1, 0, 0, 0, 0});
    guest.Run(0x0405, page);
    checkLink(0, 5);
    guest.Run(0x0C03);
    e = guest.Run(0x080E);
    CHECK(e.size() == 1 && IsCommandComplete(e[0], 0x080E) && e[0].size() == 8 && Le16(e[0], 6) == 0);
}

void TestChannelConfiguration() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    guest.Run(0x0C1A, {2});
    host.attached[0] = host.wake[0] = true;
    guest.Tick();
    guest.Accept(0);
    guest.Tick();
    AcceptRemoteChannel(guest, 0x0100, 0x0011, 0x0041);
    guest.Tick();
    guest.Events();
    const auto requests = Signals(guest.Acl());
    CHECK(requests.size() == 1 && requests[0].code == 2);
    if (requests.size() != 1) return;
    const auto cid = Le16(requests[0].data, 2);
    Bytes response{0x42, 0};
    PutLe16(response, cid);
    response.insert(response.end(), {0, 0, 0, 0});
    guest.Signal(0x0100, 3, requests[0].ident, response);
    const auto config = Signals(guest.Acl());
    CHECK(config.size() == 1 && config[0].code == 4);
    if (config.size() != 1) return;
    Bytes success;
    PutLe16(success, cid);
    success.insert(success.end(), {0, 0, 0, 0});
    guest.Signal(0x0100, 5, config[0].ident, success);

    uint8_t id = 0x41;
    auto configure = [&](uint16_t flags, const Bytes& options, uint16_t result, const Bytes& expected) {
        Bytes request;
        PutLe16(request, cid);
        PutLe16(request, flags);
        request.insert(request.end(), options.begin(), options.end());
        guest.Signal(0x0100, 4, ++id, request);
        const auto replies = Signals(guest.Acl());
        Bytes reply{0x42, 0};
        PutLe16(reply, flags);
        PutLe16(reply, result);
        reply.insert(reply.end(), expected.begin(), expected.end());
        CHECK(replies.size() == 1 && replies[0].code == 5 && replies[0].ident == id && replies[0].data == reply);
    };
    configure(0, {1, 2, 0}, 2, {});
    configure(0, {1, 2, 0, 0}, 1, {1, 2, 48, 0});
    configure(1, {1, 2, 8, 0, 0x70, 1, 5}, 0, {});
    configure(0, {0xF1, 1, 6, 0x72, 0}, 3, {0x70, 1, 5, 0x72, 0});
    CHECK(host.states[0] == LinkState::Connecting);
    configure(0, {0xF0, 0}, 0, {});
    CHECK(host.states[0] == LinkState::Ready);

    // a rejected mtu must not truncate subsequent full-length reports
    Bytes report(22, 0);
    report[0] = 0x37;
    host.input[0].push_back(report);
    guest.Tick();
    guest.Events();
    const auto acl = guest.Acl();
    CHECK(acl.size() == 1 && acl[0].size() == 31 && Le16(acl[0], 6) == 0x42 && acl[0][9] == 0x37);
}

void TestGuestClosesHidChannels() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    auto connect = [&] {
        guest.Run(0x0C1A, {0x02});
        host.attached[0] = host.wake[0] = true;
        guest.Tick();
        guest.Events();
        guest.Accept(0);
        guest.Tick();
    };
    connect();
    const auto control = AcceptRemoteChannel(guest, 0x0100, 0x0011, 0x0041);
    guest.Tick();
    const auto interrupt = AcceptRemoteChannel(guest, 0x0100, 0x0013, 0x0042);
    CHECK(host.states[0] == LinkState::Ready);

    Bytes stale;
    PutLe16(stale, interrupt);
    PutLe16(stale, control);
    guest.Signal(0x0100, 0x06, 0x41, stale);
    guest.Signal(0x0100, 0x07, 0x41, stale);
    CHECK(guest.Acl().empty() && host.states[0] == LinkState::Ready);

    host.input[0].push_back({0x30, 0, 8});
    guest.Tick();
    guest.Events();
    CHECK(controller.AclQueued() == 1);
    auto closeChannel = [&](uint16_t remoteCid, uint16_t guestCid) {
        Bytes ids;
        PutLe16(ids, remoteCid);
        PutLe16(ids, guestCid);
        guest.Signal(0x0100, 0x06, 0x42, ids);
        guest.Tick();
        guest.Events();
        const auto acl = guest.Acl();
        const auto signals = Signals(acl);
        CHECK(acl.size() == 1 && signals.size() == 1 && signals[0].code == 0x07 && signals[0].data == ids);
    };
    closeChannel(interrupt, 0x0042);
    closeChannel(control, 0x0041);
    guest.Signal(0x0100, 0x06, 0x43, {0x55, 0, 0x66, 0});
    const auto reject = Signals(guest.Acl());
    CHECK(reject.size() == 1 && reject[0].code == 1 && reject[0].data == Bytes({2, 0, 0x55, 0, 0x66, 0}));
    CHECK(host.guestDisconnects.empty());
    guest.Run(0x0C03);
    CHECK(host.guestDisconnects == std::vector<size_t>{0} && host.states[0] == LinkState::Down);

    connect();
    const auto unplug = AcceptRemoteChannel(guest, 0x0100, 0x0011, 0x0041);
    guest.Tick();
    AcceptRemoteChannel(guest, 0x0100, 0x0013, 0x0042);
    guest.SendL2cap(0x0100, unplug, {0x15});
    CHECK(host.guestDisconnects.size() == 2 && host.states[0] == LinkState::Down);
    guest.Events();

    // a refused channel drops the link before the next command in the same frame
    connect();
    const auto requests = Signals(guest.Acl());
    CHECK(requests.size() == 1);
    if (requests.size() != 1) return;
    const auto id = requests[0].ident;
    const auto cid = Le16(requests[0].data, 2);
    Bytes invalid{1, 0};
    PutLe16(invalid, cid);
    invalid.insert(invalid.end(), {0, 0, 0, 0});
    guest.Signal(0x0100, 0x03, id, invalid);
    CHECK(guest.Acl().empty());
    guest.Signal(0x0100, 0x03, id, {0, 0, 0, 0, 1, 0, 1, 0});
    guest.now += 15'000'000;
    guest.Tick();
    guest.Events();
    CHECK(host.states[0] == LinkState::Connecting && guest.Acl().empty());
    Bytes refusal{0x03, id, 8, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0x08, 0x44, 0, 0};
    guest.SendL2cap(0x0100, 1, refusal);
    CHECK(host.states[0] == LinkState::Down && guest.Acl().empty());
}

void TestDetachWithPendingPackets() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    for (size_t slot : {0, 1}) {
        host.attached[slot] = host.wake[slot] = true;
        guest.Tick();
        guest.Page(slot);
    }
    guest.Signal(0x0100, 0x08, 1, {0x11});
    guest.Signal(0x0101, 0x08, 2, {0x22});
    CHECK(controller.AclQueued() == 2);
    host.attached[0] = false;
    guest.Tick();
    const auto events = guest.Events();
    CHECK(events.size() == 2 && events[0] == Bytes({0x05, 4, 0, 0, 1, 0x13}) &&
          events[1] == Bytes({0x13, 5, 1, 1, 1, 1, 0}));
    const auto acl = guest.Acl();
    CHECK(acl.size() == 1 && Le16(acl[0], 0) == 0x2101 && acl[0].back() == 0x22);
}

void TestCrossedConnectionRequests() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    guest.Run(0x0C1A, {2});
    host.attached[0] = host.wake[0] = true;
    guest.Tick();
    auto events = guest.Events();
    CHECK(events.size() == 1 && events[0][0] == 0x04);

    // a remote waiting for acceptance is still visible to a guest scan
    guest.Run(0x0401, {0, 0x8B, 0x9E, 3, 1});
    guest.Tick();
    events = guest.Events();
    CHECK(events.size() == 1 && events[0][0] == 0x02 && events[0][8] == 0);
    guest.Run(0x0402);
    const auto addr = Controller::RemoteAddress(0);
    Bytes name(addr.begin(), addr.end());
    name.insert(name.end(), {1, 0, 0, 0});
    events = guest.Run(0x0419, name);
    CHECK(events.size() == 2 && IsCommandStatusOk(events[0], 0x0419) &&
          events[1][0] == 0x07 && events[1][2] == 0);

    events = guest.Page(0);
    CHECK(events.size() == 2 && IsCommandStatusOk(events[0], 0x0405) &&
          events[1][0] == 0x03 && events[1][2] == 0 && Le16(events[1], 3) == 0x0100);
    events = guest.Page(0);
    CHECK(events.size() == 1 && events[0][0] == 0x0F && events[0][2] == 0x0B);
    guest.now += 6'000'000;
    guest.Tick();
    CHECK(guest.Events().empty() && guest.Acl().empty());

    // only the paged remote's undelivered request is superseded
    host.attached[1] = host.wake[1] = true;
    host.attached[2] = host.wake[2] = true;
    guest.Tick();
    events = guest.Page(2);
    CHECK(events.size() == 3 && events[0][0] == 0x04 && events[0][7] == 1 &&
          IsCommandStatusOk(events[1], 0x0405) && events[2][0] == 0x03 && Le16(events[2], 3) == 0x0102);

    // the other remote left before acceptance, then wakes up again
    host.attached[1] = false;
    events = guest.Accept(1);
    CHECK(events.size() == 2 && IsCommandStatusOk(events[0], 0x0409) &&
          events[1][0] == 0x03 && events[1][2] == 0x08 && events[1][10] == 1);
    CHECK(host.states[1] == LinkState::Down && host.guestDisconnects.empty());
    host.attached[1] = host.wake[1] = true;
    guest.Tick();
    events = guest.Events();
    CHECK(events.size() == 1 && events[0][0] == 0x04 && events[0][7] == 1);

    // acceptance wins the race against an outstanding page for the same address
    host.attached[1] = false;
    events = guest.Page(1);
    CHECK(events.size() == 1 && IsCommandStatusOk(events[0], 0x0405));
    guest.Page(3);
    host.attached[1] = true;
    events = guest.Accept(1);
    CHECK(events.size() == 3 && events[2][0] == 0x03 && events[2][2] == 0 && Le16(events[2], 3) == 0x0101);
    guest.now += 6'000'000;
    guest.Tick();
    events = guest.Events();
    CHECK(events.size() == 1 && events[0][0] == 0x03 && events[0][2] == 4 && events[0][10] == 3);
    CHECK(host.states[1] == LinkState::Connecting);
}

void TestAclReassembly() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    host.attached[0] = host.wake[0] = true;
    guest.Tick();
    guest.Page(0);
    auto send = [&](const Bytes& packet) {
        controller.ReceiveAcl(packet.data(), packet.size(), guest.now);
    };

    // a valid echo prefix does not make an oversized frame valid
    send({0, 0x21, 10, 0, 5, 0, 1, 0, 8, 1, 1, 0, 0xAA, 0xBB});
    CHECK(guest.Acl().empty());
    const Bytes start{0, 0x21, 6, 0, 5, 0, 1, 0, 8, 2};
    send(start);
    send({0, 0x11, 4, 0, 1, 0, 0xAA, 0xBB});
    CHECK(guest.Acl().empty());
    send(start);
    send({0, 0x11, 3, 0, 1, 0, 0xAA});
    const auto replies = Signals(guest.Acl());
    CHECK(replies.size() == 1 && replies[0].code == 9 && replies[0].ident == 2 && replies[0].data == Bytes{0xAA});
    guest.Tick();
    const auto events = guest.Events();
    CHECK(events.size() == 1 && events[0] == Bytes({0x13, 5, 1, 0, 1, 5, 0}));
}

void TestPageDeadline() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    guest.Run(0x0C18, {8, 0}); // five milliseconds
    guest.Run(0x0C1A, {2});
    const auto addr = Controller::RemoteAddress(0);
    Bytes name(addr.begin(), addr.end());
    name.insert(name.end(), {1, 0, 0, 0});
    auto events = guest.Run(0x0419, name);
    CHECK(events.size() == 1 && IsCommandStatusOk(events[0], 0x0419));
    events = guest.Page(0);
    CHECK(events.size() == 1 && IsCommandStatusOk(events[0], 0x0405));
    events = guest.Page(0);
    CHECK(events.size() == 1 && events[0][0] == 0x0F && events[0][2] == 0x0C);
    guest.Tick();
    CHECK(guest.Events().empty());
    host.attached[0] = host.wake[0] = true;
    guest.now += 2'999;
    guest.Tick();
    events = guest.Events();
    CHECK(events.size() == 2 && events[0][0] == 0x07 && events[0][2] == 0 && events[0][9] == 'N' &&
          events[1][0] == 0x03 && events[1][2] == 0 && Le16(events[1], 3) == 0x0100);
    guest.Tick();
    CHECK(guest.Events().empty() && guest.Acl().empty());

    // at the deadline a new wake belongs to a separate connection attempt
    guest.Page(1);
    guest.now += 4'000;
    host.attached[1] = host.wake[1] = true;
    guest.Tick();
    events = guest.Events();
    CHECK(events.size() == 2 && events[0][0] == 0x03 && events[0][2] == 4 &&
          events[1][0] == 0x04 && events[1][7] == 1);
    CHECK(host.states[1] == LinkState::Down);

    // a wake already present at command time does not need an intervening tick
    host.attached[2] = host.wake[2] = true;
    events = guest.Page(2);
    CHECK(events.size() == 2 && events[1][0] == 0x03 && Le16(events[1], 3) == 0x0102);

    guest.Page(3);
    const auto cancelled = Controller::RemoteAddress(3);
    events = guest.Run(0x0408, Bytes(cancelled.begin(), cancelled.end()));
    CHECK(events.size() == 2 && IsCommandComplete(events[0], 0x0408) &&
          events[1][0] == 0x03 && events[1][2] == 2);
    host.attached[3] = host.wake[3] = true;
    guest.Tick();
    events = guest.Events();
    CHECK(events.size() == 1 && events[0][0] == 0x04 && events[0][7] == 3);
}

void TestInquiryAndPaging() {
    FakeHost host;
    Controller controller(host);
    Guest guest{controller};
    controller.Open(guest.now);
    guest.Run(0x0C45, {0x01});
    host.attached[1] = true;
    host.wake[1] = true;
    guest.Tick(); // consumes the wake; page scan is off
    auto e = guest.Run(0x0401, {0x00, 0x8B, 0x9E, 0x03, 0x01});
    CHECK(e.size() == 1 && IsCommandStatusOk(e[0], 0x0401) && host.inquiry);
    guest.Tick();
    e = guest.Events();
    CHECK(e.size() == 1 && e[0][0] == 0x22 && e[0][8] == 0x01);
    guest.Tick();
    e = guest.Events();
    CHECK(e.size() == 1 && e[0][0] == 0x01);
    CHECK(!host.inquiry);
    Bytes create;
    const BdAddr addr = Controller::RemoteAddress(1);
    create.insert(create.end(), addr.begin(), addr.end());
    create.insert(create.end(), {0x18, 0xCC, 0x01, 0x00, 0x00, 0x00, 0x00});
    e = guest.Run(0x0405, create);
    CHECK(e.size() == 2 && IsCommandStatusOk(e[0], 0x0405) && e[1][0] == 0x03 && e[1][2] == 0x00 &&
          Le16(e[1], 3) == 0x0101);

    // Paging a remote that is not there times out.
    const BdAddr missing = Controller::RemoteAddress(2);
    Bytes create2(missing.begin(), missing.end());
    create2.insert(create2.end(), {0x18, 0xCC, 0x01, 0x00, 0x00, 0x00, 0x00});
    e = guest.Run(0x0405, create2);
    CHECK(e.size() == 1);
    guest.now += 6'000'000;
    guest.Tick();
    e = guest.Events();
    CHECK(e.size() == 1 && e[0][0] == 0x03 && e[0][2] == 0x04);

    // The guest opens SDP itself on a paged remote.
    Bytes sdpReq;
    PutLe16(sdpReq, 0x0001);
    PutLe16(sdpReq, 0x0050);
    guest.Signal(0x0101, 0x02, 0x07, sdpReq);
    const auto rsp = Signals(guest.Acl());
    CHECK(rsp.size() == 2 && rsp[0].code == 0x03 && Le16(rsp[0].data, 4) == 0 && rsp[1].code == 0x04);
    if (rsp.size() != 2) return;

    guest.Signal(0x0101, 0x02, 0x08, {0x11, 0, 0x50, 0});
    const auto duplicate = Signals(guest.Acl());
    CHECK(duplicate.size() == 1 && duplicate[0].code == 1 && duplicate[0].data == Bytes({2, 0, 0, 0, 0x50, 0}));

    Bytes config;
    PutLe16(config, Le16(rsp[0].data, 0));
    config.insert(config.end(), {1, 0, 0, 0});
    guest.now += 9'900'000;
    guest.Signal(0x0101, 0x05, rsp[1].ident, config);
    const auto next = Signals(guest.Acl());
    CHECK(next.size() == 1 && next[0].code == 0x04 && next[0].data == Bytes({0x50, 0, 0, 0}));
    if (next.empty()) return;
    guest.now += 199'000;
    guest.Tick();
    CHECK(host.states[1] == LinkState::Connecting);
    config[2] = 0;
    config[4] = 4;
    guest.Signal(0x0101, 0x05, next[0].ident, config);
    guest.now += 59'000'000;
    guest.Tick();
    guest.Events();
    CHECK(host.states[1] == LinkState::Connecting && guest.Acl().empty());
    config[4] = 0;
    guest.Signal(0x0101, 0x05, next[0].ident, config);
    guest.Tick();
    guest.Events();
    CHECK(host.states[1] == LinkState::Connecting);

    // the final response ends the extended timer, but the other half still has to open
    guest.now += 11'000'000;
    guest.Tick();
    e = guest.Events();
    CHECK(e.size() == 1 && e[0][0] == 0x05 && Le16(e[0], 3) == 0x0101);
    CHECK(host.states[1] == LinkState::Down && host.guestDisconnects.empty());

    // continuation polls cannot keep the configuration open beyond two minutes
    guest.Run(0x0405, create);
    guest.Signal(0x0101, 0x02, 0x08, sdpReq);
    auto signals = Signals(guest.Acl());
    CHECK(signals.size() == 2);
    if (signals.size() != 2) return;
    config = {signals[0].data[0], signals[0].data[1], 1, 0, 0, 0};
    for (int i = 0; i < 13; ++i) {
        guest.now += 8'999'000;
        guest.Tick();
        // hci events take priority over acl packets
        const auto completed = guest.Events();
        CHECK(completed.size() == 1 && completed[0][0] == 0x13);
        guest.Signal(0x0101, 0x05, signals.back().ident, config);
        signals = Signals(guest.Acl());
        CHECK(signals.size() == 1 && signals[0].code == 0x04);
        if (signals.empty()) return;
    }
    guest.now += 3'000'000;
    guest.Tick();
    CHECK(host.states[1] == LinkState::Down);
}

void TestSdp() {
    // ServiceAttributeRequest for the whole HID record.
    const Bytes request = {0x04, 0x00, 0x01, 0x00, 0x0E, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xFF,
                           0x35, 0x05, 0x0A, 0x00, 0x00, 0xFF, 0xFF, 0x00};
    const Bytes response = Bluetooth::Sdp::HandleRequest(request.data(), request.size(), 4096);
    CHECK(response.size() > 10 && response[0] == 0x05);
    if (response.size() > 10) {
        const uint16_t count = static_cast<uint16_t>((response[5] << 8) | response[6]);
        CHECK(count == 0x01CC + 3 && response[7] == 0x36 && response[8] == 0x01 && response[9] == 0xCC);
        CHECK(response.back() == 0x00);
    }
    CHECK(Bluetooth::Sdp::WiiRemoteHidDescriptor().size() == 0xD9);

    // Continuation with a small MTU reassembles to the same list.
    Bytes assembled;
    Bytes cont = {0x00};
    for (int guard = 0; guard < 64; ++guard) {
        Bytes req = {0x04, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x40,
                     0x35, 0x05, 0x0A, 0x00, 0x00, 0xFF, 0xFF};
        req.insert(req.end(), cont.begin(), cont.end());
        req[4] = static_cast<uint8_t>(req.size() - 5);
        const Bytes part = Bluetooth::Sdp::HandleRequest(req.data(), req.size(), 48);
        CHECK(part.size() <= 48 && part[0] == 0x05);
        const uint16_t count = static_cast<uint16_t>((part[5] << 8) | part[6]);
        assembled.insert(assembled.end(), part.begin() + 7, part.begin() + 7 + count);
        cont.assign(part.begin() + 7 + count, part.end());
        if (cont.size() == 1 && cont[0] == 0) break;
    }
    CHECK(assembled.size() == 0x01CC + 3);

    // Device ID record via ServiceSearchAttribute.
    const Bytes search = {0x06, 0x00, 0x03, 0x00, 0x0F, 0x35, 0x03, 0x19, 0x12, 0x00, 0xFF, 0xFF,
                          0x35, 0x05, 0x0A, 0x00, 0x00, 0xFF, 0xFF, 0x00};
    const Bytes found = Bluetooth::Sdp::HandleRequest(search.data(), search.size(), 4096);
    CHECK(found.size() > 12 && found[0] == 0x07 && found[7] == 0x35 && found[9] == 0x36 && found[10] == 0x00 &&
          found[11] == 0x5A);
}

} // namespace

int main() {
    TestBootAndConnection();
    TestLinkPolicy();
    TestChannelConfiguration();
    TestGuestClosesHidChannels();
    TestDetachWithPendingPackets();
    TestCrossedConnectionRequests();
    TestAclReassembly();
    TestPageDeadline();
    TestInquiryAndPaging();
    TestSdp();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("bluetooth controller tests passed\n");
    return EXIT_SUCCESS;
}
