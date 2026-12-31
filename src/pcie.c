/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "adt.h"
#include "pcie.h"
#include "pmgr.h"
#include "string.h"
#include "tunables.h"
#include "utils.h"

/*
 * The ADT uses 17 register sets:
 *
 * 0:  90000000 00000006 10000000 00000000  ECAM
 * 1:  80000000 00000006 00040000 00000000  RC
 * 2:  80080000 00000006 00090000 00000000  PHY
 * 3:  800c0000 00000006 00020000 00000000  PHY IP
 * 4:  8c000000 00000006 00004000 00000000  AXI
 * 5:  3d2bc000 00000000 00001000 00000000  fuses
 * 6:  81000000 00000006 00008000 00000000  port 0 config
 * 7:  81010000 00000006 00001000 00000000  port 0 LTSSM debug
 * 8:  80084000 00000006 00004000 00000000  port 0 PHY
 * 9:  800c8000 00000006 00016610 00000000  port 0 PHY IP
   <macOS 12.0 RC and later add a per-port Intr2AXI reg here>
 * 10: 82000000 00000006 00008000 00000000  port 1 config
 * 11: 82010000 00000006 00001000 00000000  port 1 LTSSM debug
 * 12: 80088000 00000006 00004000 00000000  port 1 PHY
 * 13: 800d0000 00000006 00006000 00000000  port 1 PHY IP
   <...>
 * 14: 83000000 00000006 00008000 00000000  port 2 config
 * 15: 83010000 00000006 00001000 00000000  port 2 LTSSM debug
 * 16: 8008c000 00000006 00004000 00000000  port 2 PHY
 * 17: 800d8000 00000006 00006000 00000000  port 2 PHY IP
   <...>
 */

/* PHY registers */

#define APCIE_PHY_CTRL             0x000
#define APCIE_PHY_CTRL_CLK0REQ     BIT(0)
#define APCIE_PHY_CTRL_CLK1REQ     BIT(1)
#define APCIE_PHY_CTRL_CLK0ACK     BIT(2)
#define APCIE_PHY_CTRL_CLK1ACK     BIT(3)
#define APCIE_PHY_CTRL_RESET_T8103 BIT(7)
#define APCIE_PHY_CTRL_RESET_T8132 BIT(4)

#define APCIE_PHYIF_CTRL     0x024
#define APCIE_PHYIF_CTRL_RUN BIT(0)

/* PHY common registers */
#define APCIE_PHYCMN_CLK         0x000
#define APCIE_PHYCMN_CLK_MODE    GENMASK(1, 0) /* Guesswork */
#define APCIE_PHYCMN_CLK_MODE_ON 1
#define APCIE_PHYCMN_CLK_100MHZ  BIT(31)

/* Port registers */

#define APCIE_PORT_LINKSTS      0x208
#define APCIE_PORT_LINKSTS_UP   BIT(0)
#define APCIE_PORT_LINKSTS_BUSY BIT(2)
#define APCIE_PORT_LINKSTS_L2   BIT(6)

#define APCIE_PORT_APPCLK    0x800
#define APCIE_PORT_APPCLK_EN BIT(0)

#define APCIE_PORT_STATUS     0x804
#define APCIE_PORT_STATUS_RUN BIT(0)

#define APCIE_PORT_RESET     0x814
#define APCIE_PORT_RESET_DIS BIT(0)

#define APCIE_T602X_PORT_RESET  0x82c
#define APCIE_T602X_PORT_MSIMAP 0x3800

/* PCIe capability registers */
#define PCIE_CAP_BASE    0x70
#define PCIE_LNKCAP      0x0c
#define PCIE_LNKCAP_SLS  GENMASK(3, 0)
#define PCIE_LNKCAP_MLW  GENMASK(9, 4)
#define PCIE_LNKCAP2     0x2c
#define PCIE_LNKCAP2_SLS GENMASK(6, 1)
#define PCIE_LNKCTL2     0x30
#define PCIE_LNKCTL2_TLS GENMASK(3, 0)

/* DesignWare PCIe Core registers */

#define DWC_DBI_RO_WR    0x8bc
#define DWC_DBI_RO_WR_EN BIT(0)

#define DWC_DBI_PORT_LINK_CONTROL        0x710
#define DWC_DBI_PORT_LINK_DLL_LINK_EN    BIT(5)
#define DWC_DBI_PORT_LINK_FAST_LINK_MODE BIT(7)
#define DWC_DBI_PORT_LINK_MODE           GENMASK(21, 16)
#define DWC_DBI_PORT_LINK_MODE_1_LANE    0x1
#define DWC_DBI_PORT_LINK_MODE_2_LANES   0x3
#define DWC_DBI_PORT_LINK_MODE_4_LANES   0x7
#define DWC_DBI_PORT_LINK_MODE_8_LANES   0xf
#define DWC_DBI_PORT_LINK_MODE_16_LANES  0x1f

#define DWC_DBI_LINK_WIDTH_SPEED_CONTROL 0x80c
#define DWC_DBI_LINK_WIDTH               GENMASK(12, 8)
#define DWC_DBI_SPEED_CHANGE             BIT(17)

#define PHY_STRIDE   0x4000
#define PHYIP_STRIDE 0x40000

struct fuse_bits {
    u16 src_reg;
    u16 tgt_reg;
    u8 src_bit;
    u8 tgt_bit;
    u8 width;
};

const struct fuse_bits pcie_fuse_bits_t8103[] = {
    {0x0084, 0x6238, 4, 0, 6},   {0x0084, 0x6220, 10, 14, 3}, {0x0084, 0x62a4, 13, 17, 2},
    {0x0418, 0x522c, 27, 9, 2},  {0x0418, 0x522c, 13, 12, 3}, {0x0418, 0x5220, 18, 14, 3},
    {0x0418, 0x52a4, 21, 17, 2}, {0x0418, 0x522c, 23, 16, 5}, {0x0418, 0x5278, 23, 20, 3},
    {0x0418, 0x5018, 31, 2, 1},  {0x041c, 0x1204, 0, 2, 5},   {},
};

const struct fuse_bits pcie_fuse_bits_t6000[] = {
    {0x004c, 0x1004, 3, 2, 5},   {0x0048, 0x522c, 26, 16, 5}, {0x0048, 0x522c, 29, 9, 2},
    {0x0048, 0x522c, 26, 12, 3}, {0x0048, 0x522c, 26, 16, 5}, {0x0048, 0x52a4, 24, 17, 2},
    {0x004c, 0x5018, 2, 3, 1},   {0x0048, 0x50a4, 14, 17, 2}, {0x0048, 0x62a4, 14, 17, 2},
    {0x0048, 0x6220, 8, 14, 3},  {0x0048, 0x6238, 2, 0, 6},   {},
};

/* clang-format off */
const struct fuse_bits pcie_fuse_bits_t8112[] = {
    {0x0490, 0x6238, 0, 0, 6},   {0x0490, 0x6220, 6, 14, 3},  {0x0490, 0x62a4, 12, 17, 2},
    {0x0490, 0x5018, 14, 2, 1},  {0x0490, 0x5220, 15, 14, 3}, {0x0490, 0x52a4, 18, 17, 2},
    {0x0490, 0x5278, 20, 20, 3}, {0x0490, 0x522c, 23, 12, 3}, {0x0490, 0x522c, 26, 9, 2},
    {0x0490, 0x522c, 28, 16, 4}, {0x0494, 0x522c, 0, 20, 1},  {0x0494, 0x1204, 5, 2, 5},
    {},
};
/* clang-format on */

enum apcie_type {
    APCIE_T81XX = 0,
    APCIE_T602X = 1,
    APCIE_T8122 = 2,
    APCIE_T6031 = 3,
    APCIE_T8132 = 4,
};

struct reg_info {
    enum apcie_type type;
    enum apcie_type compat;
    int shared_reg_count;
    int config_idx;
    int rc_idx;
    int phy_common_idx;
    int phy_idx;
    u32 phy_ctrl_reset;
    int phy_ip_idx;
    int axi_idx;
    int fuse_idx;
    bool alt_phy_start;
    pcie_populate_regs_t *populate_regs;
    pcie_init_phys_t *init_phys;
    pcie_init_rc_thing_t *init_rc_thing;
};

static int t602x_populate_regs(struct pcie_controller_state *state);
static int t8103_populate_regs(struct pcie_controller_state *state);
static int t8122_populate_regs(struct pcie_controller_state *state);
static int t8103_init_phys(struct pcie_controller_state *state);
static int t602x_init_phys(struct pcie_controller_state *state);
static int t8122_init_phys(struct pcie_controller_state *state);
static int t602x_init_rc_thing(struct pcie_controller_state *state);
static int t8122_init_rc_thing(struct pcie_controller_state *state);

static const struct reg_info regs_t8103 = {
    .shared_reg_count = 6,
    .config_idx = 0,
    .rc_idx = 1,
    .phy_common_idx = -1,
    .phy_idx = 2,
    .phy_ctrl_reset = APCIE_PHY_CTRL_RESET_T8103,
    .phy_ip_idx = 3,
    .axi_idx = 4,
    .fuse_idx = 5,
    .populate_regs = t8103_populate_regs,
    .init_phys = t8103_init_phys,
    .init_rc_thing = NULL,
};

static const struct reg_info regs_t602x = {
    .type = APCIE_T602X,
    .compat = APCIE_T602X,
    .shared_reg_count = 8,
    .config_idx = 0,
    .rc_idx = 1,
    // 2 = phy unknown?
    .phy_common_idx = 3,
    .phy_idx = 4,
    .phy_ctrl_reset = APCIE_PHY_CTRL_RESET_T8103,
    .phy_ip_idx = 5,
    .axi_idx = 6,
    .fuse_idx = 7,
    .populate_regs = t602x_populate_regs,
    .init_phys = t602x_init_phys,
    .init_rc_thing = t602x_init_rc_thing,
};

static const struct reg_info regs_t8122 = {
    .type = APCIE_T8122,
    .compat = APCIE_T8122,
    .shared_reg_count = 7,
    .config_idx = 0,
    .rc_idx = 1,
    .phy_common_idx = 2,
    .phy_idx = 2,
    .phy_ctrl_reset = APCIE_PHY_CTRL_RESET_T8103,
    .phy_ip_idx = 3,
    .axi_idx = 4,
    .fuse_idx = 5,
    .populate_regs = t8122_populate_regs,
    .init_phys = t8122_init_phys,
    .init_rc_thing = t8122_init_rc_thing,
};

static const struct reg_info regs_t8132 = {
    .type = APCIE_T8132,
    .compat = APCIE_T8122,
    .shared_reg_count = 7,
    .config_idx = 0,
    .rc_idx = 1,
    .phy_common_idx = 2,
    .phy_idx = 2,
    .phy_ctrl_reset = APCIE_PHY_CTRL_RESET_T8132,
    .phy_ip_idx = 3,
    .axi_idx = 4,
    .fuse_idx = 5,
    .populate_regs = t8122_populate_regs,
    .init_phys = t8122_init_phys,
    .init_rc_thing = t8122_init_rc_thing,
};

static const struct reg_info regs_t6031 = {
    .type = APCIE_T6031,
    .compat = APCIE_T8122,
    .shared_reg_count = 8,
    .config_idx = 0,
    .rc_idx = 1,
    .phy_common_idx = 2,
    .phy_idx = 2,
    .phy_ctrl_reset = APCIE_PHY_CTRL_RESET_T8103,
    .phy_ip_idx = 3,
    .axi_idx = 4,
    .populate_regs = t8122_populate_regs,
    .init_phys = t602x_init_phys,
    .init_rc_thing = t8122_init_rc_thing,
};

static bool pcie_initialized = false;

enum PCIE_CONTROLLERS {
    APCIE,
    APCIE_GE0,
    APCIE_GE1,
    NUM_CONTROLLERS,
};

static struct pcie_controller_state controllers[NUM_CONTROLLERS];

static int t8103_populate_regs(struct pcie_controller_state *state)
{
    if (ADT_GETPROP(adt, state->adt_offset, "#ports", &state->port_count) < 0) {
        printf("pcie: Error getting port count for %s\n", state->path);
        return -1;
    }

    if (adt_get_reg(adt, state->adt_path, "reg", state->pcie_regs->config_idx, &state->config_base,
                    NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n", state->pcie_regs->config_idx,
               state->path);
        return -1;
    }

    if (adt_get_reg(adt, state->adt_path, "reg", state->pcie_regs->rc_idx, &state->rc_base, NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n", state->pcie_regs->rc_idx,
               state->path);
        return -1;
    }

    if (adt_get_reg(adt, state->adt_path, "reg", state->pcie_regs->axi_idx, &state->axi_base,
                    NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n", state->pcie_regs->axi_idx,
               state->path);
        return -1;
    }

    if (adt_get_reg(adt, state->adt_path, "reg", state->pcie_regs->phy_idx, &state->phy_base[0],
                    NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n", state->pcie_regs->phy_idx,
               state->path);
        return -1;
    }

    if (adt_get_reg(adt, state->adt_path, "reg", state->pcie_regs->phy_ip_idx,
                    &state->phy_ip_base[0], NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n", state->pcie_regs->phy_ip_idx,
               state->path);
        return -1;
    }

    state->phy_common_base = 0;

    if (adt_get_reg(adt, state->adt_path, "reg", state->pcie_regs->fuse_idx, &state->fuse_base,
                    NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n", state->pcie_regs->fuse_idx,
               state->path);
        return -1;
    }

    u32 reg_len;
    if (!adt_getprop(adt, state->adt_offset, "reg", &reg_len)) {
        printf("pcie: Error getting reg length for %s\n", state->path);
        return -1;
    }

    int port_regs = (reg_len / 16) - state->pcie_regs->shared_reg_count;

    if (port_regs % state->port_count) {
        printf("pcie: %d port registers do not evenly divide into %d ports\n", port_regs,
               state->port_count);
        return -1;
    }

    state->port_reg_cnt = port_regs / state->port_count;
    printf("pcie: ADT uses %d reg entries per port\n", state->port_reg_cnt);

    return 0;
}

static int t602x_populate_regs(struct pcie_controller_state *state)
{
    if (t8103_populate_regs(state))
        return -1;

    if (adt_get_reg(adt, state->adt_path, "reg", state->pcie_regs->phy_common_idx,
                    &state->phy_common_base, NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n", state->pcie_regs->phy_common_idx,
               state->path);
        return -1;
    }
    return 0;
}

static int t8122_populate_regs(struct pcie_controller_state *state)
{
    if (t602x_populate_regs(state))
        return -1;

    // The T8122 init seems very similar to the T602X, with different offsets,
    // and with reg[2], [3] and [4] coalesced to reg[2] in the ADT.

    for (int phy = 0; phy < state->num_phys; phy++)
        state->phy_base[phy] += 0x8000;

    state->phy_common_base += 0x4000;

    return 0;
}

int apply_controller_tunables(struct pcie_controller_state *state)
{
    if (!adt_getprop(adt, state->adt_offset, "apcie-axi2af-tunables", NULL)) {
        printf("pcie: No axi2af tunables\n");
    } else if (tunables_apply_local(state->path, "apcie-axi2af-tunables",
                                    state->pcie_regs->axi_idx)) {
        printf("pcie: Error applying %s for %s\n", "apcie-axi2af-tunables", state->path);
        return -1;
    }

    /* ??? */
    if (state->controller == APCIE)
        write32(state->rc_base + 0x4, 0);

    if (!adt_getprop(adt, state->adt_offset, "apcie-common-tunables", NULL)) {
        printf("pcie: No common tunables\n");
    } else if (tunables_apply_local(state->path, "apcie-common-tunables",
                                    state->pcie_regs->rc_idx)) {
        printf("pcie: Error applying %s for %s\n", "apcie-common-tunables", state->path);
        return -1;
    }

    if (!adt_getprop(adt, state->adt_offset, "apcie-phy-tunables", NULL)) {
        printf("pcie: No PHY tunables\n");
    } else if (tunables_apply_local(state->path, "apcie-phy-tunables", state->pcie_regs->phy_idx)) {
        printf("pcie: Error applying %s for %s\n", "apcie-phy-tunables", state->path);
        return -1;
    }

    return 0;
}

int apply_phyip_tunables(struct pcie_controller_state *state, int phy)
{
    char pll_prop[64];
    char auspma_prop[64];

    if (state->num_phys == 1) {
        strcpy(pll_prop, "apcie-phy-ip-pll-tunables");
        strcpy(auspma_prop, "apcie-phy-ip-auspma-tunables");
    } else {
        snprintf(pll_prop, sizeof(pll_prop), "apcie-phy-%d-ip-pll-tunables", phy);
        snprintf(auspma_prop, sizeof(auspma_prop), "apcie-phy-%d-ip-auspma-tunables", phy);
    }

    if (tunables_apply_local_addr(state->path, pll_prop, state->phy_ip_base[phy])) {
        printf("pcie: Error applying %s for %s\n", pll_prop, state->path);
        return -1;
    }
    if (tunables_apply_local_addr(state->path, auspma_prop, state->phy_ip_base[phy])) {
        printf("pcie: Error applying %s for %s\n", auspma_prop, state->path);
        return -1;
    }

    return 0;
}

void apply_fuses(struct pcie_controller_state *state, int phy)
{
    const struct fuse_bits *fuse_bits = state->fuse_bits;
    /* Apply "fuses". */
    for (int i = 0; fuse_bits && fuse_bits[i].width; i++) {
        u32 fuse;
        fuse = (read32(state->fuse_base + fuse_bits[i].src_reg) >> fuse_bits[i].src_bit);
        fuse &= (1 << fuse_bits[i].width) - 1;
        mask32(state->phy_ip_base[phy] + fuse_bits[i].tgt_reg,
               ((1 << fuse_bits[i].width) - 1) << fuse_bits[i].tgt_bit,
               fuse << fuse_bits[i].tgt_bit);
    }
}

static int init_phy_clk(struct pcie_controller_state *state, int phy)
{
    set32(state->phy_base[phy] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK0REQ);
    if (poll32(state->phy_base[phy] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK0ACK,
               APCIE_PHY_CTRL_CLK0ACK, 50000)) {
        printf("pcie: Timeout enabling PHY CLK0\n");
        return -1;
    }

    set32(state->phy_base[phy] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK1REQ);
    if (poll32(state->phy_base[phy] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK1ACK,
               APCIE_PHY_CTRL_CLK1ACK, 50000)) {
        printf("pcie: Timeout enabling PHY CLK1\n");
        return -1;
    }

    clear32(state->phy_base[phy] + APCIE_PHY_CTRL, state->pcie_regs->phy_ctrl_reset);
    udelay(1);

    return 0;
}

static int t8103_init_phys(struct pcie_controller_state *state)
{
    for (int phy = 0; phy < state->num_phys; phy++) {
        if (init_phy_clk(state, phy))
            return -1;

        set32(state->rc_base + APCIE_PHYIF_CTRL, APCIE_PHYIF_CTRL_RUN);
        udelay(1);

        apply_fuses(state, phy);
        if (apply_phyip_tunables(state, phy))
            return -1;
    }

    return 0;
}

static int t8122_init_phys(struct pcie_controller_state *state)
{
    for (int phy = 0; phy < state->num_phys; phy++) {
        if (init_phy_clk(state, phy))
            return -1;

        set32(state->phy_base[phy] + 4, 0x01);
        apply_phyip_tunables(state, phy);
        set32(state->phy_base[phy] + 4, 0x10);
    }

    mask32(state->phy_common_base + APCIE_PHYCMN_CLK, APCIE_PHYCMN_CLK_MODE,
           FIELD_PREP(APCIE_PHYCMN_CLK_MODE, 1));

    // Why always PHY 1 in this case?
    u32 off = state->num_phys > 1 ? PHY_STRIDE : 0;
    if (poll32(state->phy_base[0] + off + 0x8, 1, 1, 250000)) {
        printf("pcie: PHY clock enable timed out\n");
        return -1;
    }

    for (int phy = 0; phy < state->num_phys; phy++) {
        if (state->pcie_regs->type == APCIE_T602X) {
            set32(state->phy_base[phy] + APCIE_PHY_CTRL, 0x300);
        } else if (state->pcie_regs->compat == APCIE_T8122) {
            set32(state->phy_base[phy] + APCIE_PHY_CTRL, 0x200);
        }
    }

    return 0;
}

static int t602x_init_phys(struct pcie_controller_state *state)
{
    if (poll32(state->phy_common_base + APCIE_PHYCMN_CLK, APCIE_PHYCMN_CLK_100MHZ,
               APCIE_PHYCMN_CLK_100MHZ, 250000)) {
        printf("pcie: Reference clock not available\n");
        return -1;
    }

    if (t8122_init_phys(state))
        return -1;

    return 0;
}

static int t8122_init_rc_thing(struct pcie_controller_state *state)
{
    write32(state->rc_base + 0x54, 0x140);
    write32(state->rc_base + 0x50, 0x1);
    if (poll32(state->rc_base + 0x58, 1, 1, 250000)) {
        printf("pcie: Failed to initialize RC thing\n");
        return -1;
    }
    return 0;
}

static int t602x_init_rc_thing(struct pcie_controller_state *state)
{
    if (t8122_init_rc_thing(state))
        return -1;
    if (state->controller == APCIE)
        clear32(state->rc_base + 0x3c, 0x1);
    pmgr_adt_power_disable_index(state->path, 1);
    return 0;
}

static int populate_port_regs(struct pcie_controller_state *state, u32 port)
{
    if (adt_get_reg(adt, state->adt_path, "reg",
                    port * state->port_reg_cnt + state->pcie_regs->shared_reg_count,
                    &state->port_base[port], NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n",
               port * state->port_reg_cnt + state->pcie_regs->shared_reg_count, state->path);
        return -1;
    }

    if (adt_get_reg(adt, state->adt_path, "reg",
                    port * state->port_reg_cnt + state->pcie_regs->shared_reg_count + 1,
                    &state->port_ltssm_base[port], NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n",
               port * state->port_reg_cnt + state->pcie_regs->shared_reg_count + 1, state->path);
        return -1;
    }

    if (adt_get_reg(adt, state->adt_path, "reg",
                    port * state->port_reg_cnt + state->pcie_regs->shared_reg_count + 2,
                    &state->port_phy_base[port], NULL)) {
        printf("pcie: Error getting reg with index %d for %s\n",
               port * state->port_reg_cnt + state->pcie_regs->shared_reg_count + 2, state->path);
        return -1;
    }

    if (state->port_reg_cnt >= 5) {
        if (adt_get_reg(adt, state->adt_path, "reg",
                        port * state->port_reg_cnt + state->pcie_regs->shared_reg_count + 4,
                        &state->port_intr2axi_base[port], NULL)) {
            printf("pcie: Error getting reg with index %d for %s\n",
                   port * state->port_reg_cnt + state->pcie_regs->shared_reg_count + 4,
                   state->path);
            return -1;
        }
    } else {
        state->port_intr2axi_base[port] = 0;
    }

    return 0;
}

static int init_port(struct pcie_controller_state *state, u32 port)
{
    char bridge[64];
    int bridge_offset;
    u64 config_base = state->config_base + port * (1 << 15);

    /*
     * Initialize RC port.
     */

    switch (state->controller) {
        case APCIE:
            snprintf(bridge, sizeof(bridge), "%s/pci-bridge%d", state->path, port);
            break;
        case APCIE_GE0:
            strcpy(bridge, "/arm-io/apcie-ge0/pci-ge0-bridge");
            break;
        case APCIE_GE1:
            strcpy(bridge, "/arm-io/apcie-ge1/pci-ge1-bridge");
            break;
    }

    if ((bridge_offset = adt_path_offset(adt, bridge)) < 0)
        return 0;

    printf("pcie: Initializing port %d\n", port);

    if (populate_port_regs(state, port))
        return -1;

    if (state->pcie_regs->type == APCIE_T602X) {
        set32(state->rc_base + 0x3c, 0x1);

        // ??????
        if (state->controller == APCIE)
            write32(state->port_base[port] + 0x10, 0x2);
    }

    if (state->pcie_regs->type == APCIE_T6031) {
        clear32(state->axi_base + 0x600, BIT(16));
    }

    if (state->pcie_regs->type == APCIE_T602X || state->pcie_regs->compat == APCIE_T8122) {
        write32(state->port_base[port] + 0x88, 0x110);
        write32(state->port_base[port] + 0x100, 0xffffffff);
        write32(state->port_base[port] + 0x148, 0xffffffff);
        write32(state->port_base[port] + 0x210, 0xffffffff);
        write32(state->port_base[port] + 0x80, 0x0);
        write32(state->port_base[port] + 0x84, 0x0);
        if (state->pcie_regs->type == APCIE_T602X) {
            write32(state->port_base[port] + 0x104, 0x7fffffff);
        } else if (state->pcie_regs->compat == APCIE_T8122) {
            write32(state->port_base[port] + 0x104, 0xfffffff0);
        }
        write32(state->port_base[port] + 0x124, 0x100);
        write32(state->port_base[port] + 0x16c, 0x0);
        write32(state->port_base[port] + 0x13c, 0x10);
        write32(state->port_base[port] + 0x800, 0x100100);
        write32(state->port_base[port] + 0x808, 0x1000ff);
        write32(state->port_base[port] + 0x82c, 0x0);
        if (state->pcie_regs->compat == APCIE_T8122) {
            for (int i = 0; i < 16; i++) {
                write32(state->port_base[port] + 0x3000 + 4 * i, 0);
            }
        }
        // It seems fine to write the full range (512) here.
        for (int i = 0; i < 512; i++) {
            write32(state->port_base[port] + APCIE_T602X_PORT_MSIMAP + 4 * i, 0);
        }
        if (state->pcie_regs->type == APCIE_T602X) {
            write32(state->port_base[port] + 0x397c, 0x0);
        }
        if (state->controller == APCIE)
            write32(state->port_base[port] + 0x130, 0x3000000);
        else
            write32(state->port_base[port] + 0x130, 0x3000008);
        write32(state->port_base[port] + 0x140, 0x10);
        write32(state->port_base[port] + 0x144, 0x253770);
        write32(state->port_base[port] + 0x21c, 0x0);
        write32(state->port_base[port] + 0x834, 0x0);
        if (state->controller != APCIE || state->pcie_regs->compat == APCIE_T8122)
            write32(state->port_base[port] + 0x83c, 0x0);
    }

    if (tunables_apply_local_addr(bridge, "apcie-config-tunables", state->port_base[port])) {
        printf("pcie: Error applying %s for %s\n", "apcie-config-tunables", bridge);
        return -1;
    }

    set32(state->port_base[port] + APCIE_PORT_APPCLK, APCIE_PORT_APPCLK_EN);

    if (state->pcie_regs->type == APCIE_T602X || state->pcie_regs->compat == APCIE_T8122) {
        clear32(state->port_phy_base[port] + APCIE_PHY_CTRL,
                APCIE_PHY_CTRL_CLK0REQ | APCIE_PHY_CTRL_CLK1REQ);

        set32(state->port_phy_base[port] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK0REQ);
        if (poll32(state->port_phy_base[port] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK0ACK,
                   APCIE_PHY_CTRL_CLK0ACK, 50000)) {
            printf("pcie: Timeout enabling PHY CLK0\n");
            return -1;
        }

        set32(state->port_phy_base[port] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK1REQ);
        if (poll32(state->port_phy_base[port] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK1ACK,
                   APCIE_PHY_CTRL_CLK1ACK, 50000)) {
            printf("pcie: Timeout enabling PHY CLK1\n");
            return -1;
        }

        if (state->pcie_regs->type == APCIE_T602X) {
            clear32(state->port_phy_base[port] + APCIE_PHY_CTRL, 0x4000);
        } else if (state->pcie_regs->compat == APCIE_T8122) {
            clear32(state->port_phy_base[port] + APCIE_PHY_CTRL, 0x10);
        }
        set32(state->port_phy_base[port] + APCIE_PHY_CTRL, 0x200);
        set32(state->port_phy_base[port] + APCIE_PHY_CTRL, 0x400);

        set32(state->port_base[port] + APCIE_T602X_PORT_RESET, APCIE_PORT_RESET_DIS);
    } else {
        /* PERSTN */
        set32(state->port_base[port] + APCIE_PORT_RESET, APCIE_PORT_RESET_DIS);
    }

    if (poll32(state->port_base[port] + APCIE_PORT_STATUS, APCIE_PORT_STATUS_RUN,
               APCIE_PORT_STATUS_RUN, 250000)) {
        printf("pcie: Port failed to come up on %s\n", bridge);
        return -1;
    }

    if (state->pcie_regs->type == APCIE_T602X && state->controller != APCIE) {
        write32(state->port_ltssm_base[port] + 0x10, 0x2);
        write32(state->port_ltssm_base[port] + 0x1c, 0x4);
        set32(state->port_ltssm_base[port] + 0x20, 0x2);
        write32(state->port_ltssm_base[port] + 0x14, 0x1);

        clear32(state->port_base[port] + APCIE_PORT_APPCLK, 0x100);
    }

    if (poll32(state->port_base[port] + APCIE_PORT_LINKSTS, APCIE_PORT_LINKSTS_BUSY, 0, 250000)) {
        printf("pcie: Port failed to become idle on %s\n", bridge);
        return -1;
    }

    /* Do it again? */
    if (state->pcie_regs->type == APCIE_T602X && state->controller == APCIE) {
        clear32(state->port_base[port] + APCIE_T602X_PORT_RESET, APCIE_PORT_RESET_DIS);
        set32(state->port_base[port] + APCIE_T602X_PORT_RESET, APCIE_PORT_RESET_DIS);

        if (poll32(state->port_base[port] + APCIE_PORT_LINKSTS, APCIE_PORT_LINKSTS_BUSY, 0,
                   250000)) {
            printf("pcie: Port failed to become idle (2) on %s\n", bridge);
            return -1;
        }

        udelay(1000);

        write32(state->port_ltssm_base[port] + 0x10, 0x2);
        write32(state->port_ltssm_base[port] + 0x1c, 0x4);
        set32(state->port_ltssm_base[port] + 0x20, 0x2);
        write32(state->port_ltssm_base[port] + 0x14, 0x1);
    }

    /* Make Designware PCIe Core registers writable. */
    set32(config_base + DWC_DBI_RO_WR, DWC_DBI_RO_WR_EN);

    if (tunables_apply_local_addr(bridge, "pcie-rc-tunables", config_base)) {
        printf("pcie: Error applying %s for %s\n", "pcie-rc-tunables", bridge);
        return -1;
    }
    if (tunables_apply_local_addr(bridge, "pcie-rc-gen3-shadow-tunables", config_base)) {
        printf("pcie: Error applying %s for %s\n", "pcie-rc-gen3-shadow-tunables", bridge);
        return -1;
    }
    if (tunables_apply_local_addr(bridge, "pcie-rc-gen4-shadow-tunables", config_base)) {
        printf("pcie: Error applying %s for %s\n", "pcie-rc-gen4-shadow-tunables", bridge);
        return -1;
    }

    u32 max_speed;
    if (ADT_GETPROP(adt, bridge_offset, "maximum-link-speed", &max_speed) >= 0) {
        /* Some devices override "maximum-link-speed" in the device child nodes.
         * The property used for the link speed seems to be ad-hoc made up.
         * The 10 GB ethernet adapter uses "target-link-speed" and the SD card
         * reader uses "expected-link-speed". Assume that PCIe link speed override
         * resides in the first (only?) child node.
         */
        if (max_speed == 1) {
            int np = adt_first_child_offset(adt, bridge_offset);
            if (np >= 0) {
                int target_speed;
                if (ADT_GETPROP(adt, np, "target-link-speed", &target_speed) >= 0 &&
                    target_speed > 0) {
                    max_speed = target_speed;
                } else if (ADT_GETPROP(adt, np, "expected-link-speed", &target_speed) >= 0 &&
                           target_speed > 0) {
                    max_speed = target_speed;
                }
            }
        }

        printf("pcie: Port %d max speed = %d\n", port, max_speed);

        if (max_speed == 0) {
            printf("pcie: Invalid max-speed\n");
            return -1;
        }

        mask32(config_base + PCIE_CAP_BASE + PCIE_LNKCAP, PCIE_LNKCAP_SLS,
               FIELD_PREP(PCIE_LNKCAP_SLS, max_speed));

        mask32(config_base + PCIE_CAP_BASE + PCIE_LNKCAP2, PCIE_LNKCAP2_SLS,
               FIELD_PREP(PCIE_LNKCAP2_SLS, (1 << max_speed) - 1));

        mask16(config_base + PCIE_CAP_BASE + PCIE_LNKCTL2, PCIE_LNKCTL2_TLS,
               FIELD_PREP(PCIE_LNKCTL2_TLS, max_speed));

        set32(config_base + DWC_DBI_LINK_WIDTH_SPEED_CONTROL, DWC_DBI_SPEED_CHANGE);
    }

    /* Max link width */
    mask32(config_base + DWC_DBI_PORT_LINK_CONTROL, DWC_DBI_PORT_LINK_MODE,
           FIELD_PREP(DWC_DBI_PORT_LINK_MODE, state->lane_mode));
    mask32(config_base + DWC_DBI_LINK_WIDTH_SPEED_CONTROL, DWC_DBI_LINK_WIDTH,
           FIELD_PREP(DWC_DBI_LINK_WIDTH, state->link_width));
    mask32(config_base + PCIE_CAP_BASE + PCIE_LNKCAP, PCIE_LNKCAP_MLW,
           FIELD_PREP(PCIE_LNKCAP_MLW, state->link_width));

    /* Make Designware PCIe Core registers readonly. */
    clear32(config_base + DWC_DBI_RO_WR, DWC_DBI_RO_WR_EN);

    if (state->pcie_regs->type == APCIE_T602X || state->pcie_regs->type == APCIE_T6031) {
        write32(state->port_base[port] + 0x4020, 0x3);
        if (state->port_intr2axi_base[port])
            write32(state->port_intr2axi_base[port] + 0x80, 0x1);

        clear32(state->rc_base + 0x3c, 0x1);
        for (int i = 0; i < 32; i++)
            write32(state->port_base[port] + APCIE_T602X_PORT_MSIMAP + 4 * i, 0x80000000 | i);
    }

    read32(state->port_base[port] + APCIE_PORT_LINKSTS);

    return 0;
}

static int pcie_init_controller(int controller, const char *path)
{
    struct pcie_controller_state *state = &controllers[controller];
    state->controller = controller;
    state->path = path;
    state->lane_mode = DWC_DBI_PORT_LINK_MODE_1_LANE;
    state->link_width = 1;

    state->initialized = false;
    state->num_phys = 1;

    state->adt_offset = adt_path_offset_trace(adt, path, state->adt_path);
    if (state->adt_offset < 0) {
        printf("pcie: Error getting node %s\n", path);
        return -1;
    }

    if (adt_is_compatible(adt, state->adt_offset, "apcie,t8103")) {
        state->fuse_bits = pcie_fuse_bits_t8103;
        state->pcie_regs = &regs_t8103;
        printf("pcie: Initializing t8103 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t6000")) {
        state->fuse_bits = pcie_fuse_bits_t6000;
        state->pcie_regs = &regs_t8103;
        printf("pcie: Initializing t6000 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t8112")) {
        state->fuse_bits = pcie_fuse_bits_t8112;
        state->pcie_regs = &regs_t8103;
        printf("pcie: Initializing t8112 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t8122")) {
        state->fuse_bits = NULL;
        state->pcie_regs = &regs_t8122;
        printf("pcie: Initializing t8122 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t6030")) {
        state->fuse_bits = NULL;
        state->pcie_regs = &regs_t8122;
        printf("pcie: Initializing t6030 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t6020")) {
        state->fuse_bits = NULL;
        state->pcie_regs = &regs_t602x;
        printf("pcie: Initializing t6020 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t6031")) {
        state->fuse_bits = NULL;
        state->pcie_regs = &regs_t6031;
        printf("pcie: Initializing t6031 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t8132")) {
        state->fuse_bits = NULL;
        state->pcie_regs = &regs_t8132;
        printf("pcie: Initializing t8132 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie,t6040")) {
        state->fuse_bits = NULL;
        state->pcie_regs = &regs_t8132;
        printf("pcie: Initializing t6040 PCIe controller\n");
    } else if (adt_is_compatible(adt, state->adt_offset, "apcie-ge,t6020")) {
        u32 lane_cfg;
        state->fuse_bits = NULL;
        state->pcie_regs = &regs_t602x;

        printf("pcie: Initializing t6020 PCIe GE controller\n");
        if (ADT_GETPROP(adt, state->adt_offset, "lane-cfg", &lane_cfg) < 0) {
            printf("pcie: Error getting lane_cfg for %s\n", path);
            return -1;
        }
        switch (lane_cfg) {
            case 0:
                state->num_phys = 4;
                state->lane_mode = DWC_DBI_PORT_LINK_MODE_16_LANES;
                state->link_width = 16;
                break;
            case 1:
                state->num_phys = 2;
                state->lane_mode = DWC_DBI_PORT_LINK_MODE_8_LANES;
                state->link_width = 8;
                break;
            default:
                printf("pcie: Unknown lane config %d for %s\n", lane_cfg, path);
                return -1;
        }
    } else {
        printf("pcie: Unsupported compatible\n");
        return -1;
    }

    if (state->pcie_regs->populate_regs(state))
        return -1;

    if (pmgr_adt_power_enable(path)) {
        printf("pcie: Error enabling power for %s\n", path);
        return -1;
    }

    if (apply_controller_tunables(state))
        return -1;
    if (state->pcie_regs->init_phys(state))
        return -1;

    if (state->pcie_regs->init_rc_thing && state->pcie_regs->init_rc_thing(state))
        return -1;

    for (u32 port = 0; port < state->port_count; port++)
        if (init_port(state, port))
            return -1;

    printf("pcie: Initialized controller %d\n", controller);
    state->initialized = true;

    return 0;
}

int pcie_init(void)
{
    bool success = false;

    if (pcie_initialized)
        return 0;

    success |= pcie_init_controller(APCIE, "/arm-io/apcie") == 0;
    success |= pcie_init_controller(APCIE, "/arm-io/apcie0") == 0;
    success |= pcie_init_controller(APCIE_GE0, "/arm-io/apcie-ge0") == 0;
    success |= pcie_init_controller(APCIE_GE1, "/arm-io/apcie-ge1") == 0;

    if (success)
        pcie_initialized = true;

    return success ? 0 : -1;
}

int pcie_shutdown(void)
{
    if (!pcie_initialized)
        return 0;

    for (u32 controller = 0; controller < NUM_CONTROLLERS; controller++) {
        struct pcie_controller_state *state = &controllers[controller];

        if (!state->initialized)
            continue;

        for (u32 port = 0; port < state->port_count; port++) {
            if (state->pcie_regs->type == APCIE_T602X)
                clear32(state->port_base[port] + APCIE_T602X_PORT_RESET, APCIE_PORT_RESET_DIS);
            else
                clear32(state->port_base[port] + APCIE_PORT_RESET, APCIE_PORT_RESET_DIS);
            clear32(state->port_base[port] + APCIE_PORT_APPCLK, APCIE_PORT_APPCLK_EN);
        }

        for (int phy = 0; phy < state->num_phys; phy++) {
            clear32(state->phy_base[phy] + APCIE_PHY_CTRL, state->pcie_regs->phy_ctrl_reset);
            clear32(state->phy_base[phy] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK1REQ);
            clear32(state->phy_base[phy] + APCIE_PHY_CTRL, APCIE_PHY_CTRL_CLK0REQ);
        }

        state->initialized = false;
    }

    pcie_initialized = false;
    printf("pcie: Shutdown.\n");

    return 0;
}
