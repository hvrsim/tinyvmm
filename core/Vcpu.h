#pragma once

namespace tinyvmm {

// Abstract virtual CPU. A backend-specific implementation drives the guest with
// run(), dispatching trapped I/O to the IoBus until the guest halts.
class Vcpu {
public:
    virtual ~Vcpu() = default;

    virtual void run() = 0;
};

} // namespace tinyvmm
