// SPDX-License-Identifier: MIT
#include "ArmCpuIrqStormGuard.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

int main()
{
    // 1. Timer (27) and IPI (0, SPI IPI 100..111) are NEVER masked even past 16,384
    for (uint32_t prot : {0u, 1u, 25u, 26u, 27u, 100u, 111u}) {
        ArmCpuIrqStormState st{};
        for (uint32_t i = 0; i < 20000u; ++i)
            assert(armCpuCheckIrqStorm(st, prot, true, 100u, 12u) == IrqStormAction::Continue);
    }
    // 2. Peripheral IRQ (e.g. SPI 300) triggers MaskIntid exactly at 16,384
    ArmCpuIrqStormState st{};
    uint32_t masks = 0;
    for (uint32_t i = 1; i <= 16383u; ++i)
        assert(armCpuCheckIrqStorm(st, 300u, true, 100u, 12u) == IrqStormAction::Continue);
    assert(armCpuCheckIrqStorm(st, 300u, true, 100u, 12u) == IrqStormAction::MaskIntid);
    masks++;
    // Does not re-mask repeatedly while still waiting
    for (uint32_t i = 16385u; i <= 200000u; ++i) {
        IrqStormAction a = armCpuCheckIrqStorm(st, 300u, true, 100u, 12u);
        assert(a == IrqStormAction::Continue);
    }
    // 3. Total > 200,000 triggers Panic
    assert(armCpuCheckIrqStorm(st, 300u, true, 100u, 12u) == IrqStormAction::Panic);
    assert(masks == 1u);
    std::puts("PASS: ArmCpuIrqStormGuard (protects timer/IPI, masks peripheral at 16384, panics > 200000)");
    return 0;
}
