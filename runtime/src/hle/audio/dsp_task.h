#pragma once

#include "dsp/execute.h"
#include "dsp_rom.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>

namespace AxDspHle {

// the cpu side of the dsp: boot, mailboxes and the interrupt latch. guest thread only.
// the owner supplies guest memory, and never gets called back into guest code from here.
class DspTask : protected WiiDsp::Host {
public:
    static constexpr uint16_t kRomEntry = 0x8000;

    // every reset keeps the boot rom and coefficients that are in the core.
    DspTask() {
        m_core.host = this;
        m_core.irom = WiiDsp::BootRom;
    }
    DspTask(const DspTask&) = delete;
    DspTask& operator=(const DspTask&) = delete;

    // starts the boot rom, which posts its ready mail and waits for commands.
    void Reset() {
        WiiDsp::Core core;
        core.host = this;
        core.irom = m_core.irom;
        core.coef = m_core.coef;
        core.pc = kRomEntry;
        core.imageId = core.ImageId();
        m_core = core;
        m_pending.clear();
        m_interrupt = false;
    }

    void Stop() {
        Reset();
        m_core.control |= kHalt;
    }

    bool Boot(uint32_t program, uint32_t length, uint32_t iramAddress, uint16_t initVector) {
        if (!length || length % 2 || iramAddress >= m_core.iram.size() ||
            length / 2 > m_core.iram.size() - iramAddress || initVector >= m_core.iram.size()) {
            return false;
        }
        Reset();
        Run(128);
        if (ReadMail() != 0x8071feed) return false;
        // let the rom upload the program and set the initial registers.
        for (uint32_t mail : {0x80f3a001u, program, 0x80f3c002u, iramAddress, 0x80f3a002u, length,
                              0x80f3b002u, 0u, 0x80f3d001u, uint32_t(initVector)}) {
            SendMail(mail);
            RunUntilMailTaken(128);
            if (CpuMailFull()) return false;
        }
        return m_core.codeVersion != 0;
    }

    // stops early once the dsp is only waiting for the cpu. returns the executed instructions.
    unsigned Run(unsigned budget) { return RunWhile(budget, [] { return true; }); }

    // gives the dsp a chance to take the last mail without starting the work it asks for.
    void RunUntilMailTaken(unsigned budget) {
        RunWhile(budget, [this] { return CpuMailFull(); });
    }

    void AssertInterrupt() { m_core.ExternalInterrupt(); }
    bool InterruptRequested() const { return (m_core.control & kInterruptRequest) || (m_core.exceptions & 0x80); }

    bool Halted() const { return (m_core.control & kHalt) != 0; }
    void SetHalted(bool halted) { m_core.control = (m_core.control & ~kHalt) | (halted ? kHalt : 0); }
    bool InBootRom() const { return m_core.pc >= kRomEntry; }

    void SendMail(uint32_t mail) {
        if (CpuMailFull()) m_pending.push_back(mail);
        else m_core.cpuMail = mail | kMailFull;
    }
    bool CpuMailFull() const { return (m_core.cpuMail & kMailFull) != 0; }
    bool HasMail() const { return (m_core.dspMail & kMailFull) != 0; }
    uint32_t PeekMail() const { return m_core.dspMail; }

    uint32_t ReadMail() {
        const uint32_t mail = m_core.dspMail;
        m_core.dspMail &= ~kMailFull;
        return mail;
    }

    bool InterruptPending() const { return m_interrupt; }
    void AcknowledgeInterrupt() { m_interrupt = false; }

protected:
    // the dsp keeps running while the cpu has the interrupt masked.
    void Interrupt() override {
        m_core.irq = false;
        m_interrupt = true;
    }

    WiiDsp::Core m_core;

private:
    static constexpr uint32_t kMailFull = 0x80000000u;
    static constexpr uint16_t kInterruptRequest = 2;
    static constexpr uint16_t kHalt = 4;
    static constexpr unsigned kIdleCheckInterval = 128;

    template <typename Condition>
    unsigned RunWhile(unsigned budget, Condition condition) {
        unsigned used = 0;
        while (used < budget && !Halted() && condition()) {
            const uint32_t effects = m_core.effects;
            used += WiiDsp::Run(m_core, std::min(budget - used, kIdleCheckInterval));
            if (!m_pending.empty() && !CpuMailFull()) {
                m_core.cpuMail = m_pending.front() | kMailFull;
                m_pending.pop_front();
                ++m_core.effects;
            }
            if (m_core.effects == effects && Waiting(used, budget)) break;
        }
        return used;
    }

    // a loop that gets back to the same state without changing anything only ends once the cpu does something,
    // whether it polls a mailbox or the program's own memory.
    bool Waiting(unsigned& used, unsigned budget) {
        const uint32_t effects = m_core.effects;
        const uint16_t pc = m_core.pc;
        const auto registers = m_core.r;
        const auto stacks = m_core.sp;
        for (unsigned limit = std::min(budget - used, kIdleCheckInterval); limit; --limit) {
            used += WiiDsp::Run(m_core, 1);
            if (m_core.effects != effects || Halted()) return false;
            if (m_core.pc == pc && m_core.r == registers && m_core.sp == stacks) return true;
        }
        return false;
    }

    std::deque<uint32_t> m_pending;
    bool m_interrupt = false;
};

} // namespace AxDspHle
