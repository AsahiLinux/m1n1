/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "adt.h"
#include "pmgr.h"
#include "pwm.h"
#include "utils.h"

#define PWM_CTRL               0x00
#define PWM_CTRL_ENABLE        BIT(0)
#define PWM_CTRL_MODE          BIT(2)
#define PWM_CTRL_UPDATE        BIT(5)
#define PWM_CTRL_TRIGGER       BIT(9)
#define PWM_CTRL_INVERT        BIT(10)
#define PWM_CTRL_OUTPUT_ENABLE BIT(14)

#define PWM_ON_CYCLES  0x1c
#define PWM_OFF_CYCLES 0x18

#define PWM_CLOCK 24000000
#define PWM_FREQ  25000

int pwm_set(u64 reg, u32 value)
{
    if (value > 100)
        value = 100;

    int period = PWM_CLOCK / PWM_FREQ;

    int on_cycles = (period * value) / 100;
    int off_cycles = period - on_cycles;

    write32(reg + PWM_ON_CYCLES, on_cycles);
    write32(reg + PWM_OFF_CYCLES, off_cycles);
    write32(reg + PWM_CTRL, PWM_CTRL_ENABLE | PWM_CTRL_OUTPUT_ENABLE | PWM_CTRL_UPDATE);

    return 0;
}

static const char *kbd_pwm_nodes[] = {
    "/arm-io/pwm0",
    "/arm-io/fpwm1",
    "/arm-io/fpwm",
};

int pwm_set_kbd_backlight(u32 value)
{
    for (size_t i = 0; i < ARRAY_SIZE(kbd_pwm_nodes); i++) {
        int path[8] = {0};
        int node;

        node = adt_path_offset_trace(adt, kbd_pwm_nodes[i], path);
        if (node < 0 || !adt_is_compatible(adt, node, "fpwm,s5l8920x"))
            continue;

        int backlight = adt_subnode_offset(adt, node, "kbd-backlight");
        if (backlight < 0)
            continue;

        u64 reg, size;
        int ret = adt_get_reg(adt, path, "reg", 0, &reg, &size);
        if (ret < 0)
            return ret;

        printf("ADT: Found keyboard backlight PWM %s at 0x%010lx\n", kbd_pwm_nodes[i], reg);

        pmgr_adt_power_enable(kbd_pwm_nodes[i]);

        return pwm_set(reg, value);
    }

    return 0;
}
