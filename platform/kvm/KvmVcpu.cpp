#include "platform/kvm/KvmVcpu.h"

#include "core/IoBus.h"

#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tinyvmm {

namespace {

[[noreturn]] void throwErrno(const char* what)
{
    throw std::system_error(errno, std::generic_category(), what);
}

} // namespace

std::unique_ptr<Vcpu> KvmVcpu::create(int vcpuFd, std::size_t mmapSize, IoBus& ioBus)
{
    void* mapping = ::mmap(nullptr, mmapSize, PROT_READ | PROT_WRITE, MAP_SHARED, vcpuFd, 0);
    if (mapping == MAP_FAILED) {
        ::close(vcpuFd);
        throwErrno("mmap(kvm_run)");
    }

    std::unique_ptr<KvmVcpu> vcpu(new KvmVcpu(vcpuFd, mmapSize, static_cast<::kvm_run*>(mapping), ioBus));
    vcpu->resetToRealMode();
    return vcpu;
}

KvmVcpu::KvmVcpu(int vcpuFd, std::size_t mmapSize, ::kvm_run* run, IoBus& ioBus)
    : m_vcpuFd(vcpuFd)
    , m_mmapSize(mmapSize)
    , m_run(run)
    , m_ioBus(ioBus)
{
}

KvmVcpu::~KvmVcpu()
{
    if (m_run)
        ::munmap(m_run, m_mmapSize);
    if (m_vcpuFd >= 0)
        ::close(m_vcpuFd);
}

void KvmVcpu::resetToRealMode()
{
    kvm_sregs sregs {};
    if (::ioctl(m_vcpuFd, KVM_GET_SREGS, &sregs) < 0)
        throwErrno("KVM_GET_SREGS");

    // Flat real mode starting at guest physical address 0.
    sregs.cs.base = 0;
    sregs.cs.selector = 0;
    if (::ioctl(m_vcpuFd, KVM_SET_SREGS, &sregs) < 0)
        throwErrno("KVM_SET_SREGS");

    kvm_regs regs {};
    regs.rip = 0;
    regs.rflags = 0x2; // Bit 1 is reserved and must be set.
    if (::ioctl(m_vcpuFd, KVM_SET_REGS, &regs) < 0)
        throwErrno("KVM_SET_REGS");
}

void KvmVcpu::run()
{
    for (;;) {
        if (::ioctl(m_vcpuFd, KVM_RUN, 0) < 0) {
            if (errno == EINTR)
                continue;
            throwErrno("KVM_RUN");
        }

        switch (m_run->exit_reason) {
        case KVM_EXIT_IO: {
            auto* page = reinterpret_cast<std::uint8_t*>(m_run);
            std::uint8_t* data = page + m_run->io.data_offset;
            for (std::uint32_t i = 0; i < m_run->io.count; ++i) {
                std::uint8_t* slot = data + i * m_run->io.size;
                if (m_run->io.direction == KVM_EXIT_IO_OUT) {
                    std::uint32_t value = 0;
                    std::memcpy(&value, slot, m_run->io.size);
                    m_ioBus.write(m_run->io.port, m_run->io.size, value);
                } else {
                    std::uint32_t value = m_ioBus.read(m_run->io.port, m_run->io.size);
                    std::memcpy(slot, &value, m_run->io.size);
                }
            }
            break;
        }
        case KVM_EXIT_HLT:
            return;
        case KVM_EXIT_SHUTDOWN:
            throw std::runtime_error("guest entered shutdown state (triple fault)");
        default:
            throw std::runtime_error("unhandled KVM exit reason " + std::to_string(m_run->exit_reason));
        }
    }
}

} // namespace tinyvmm
