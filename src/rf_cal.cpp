#include "rf_cal.h"
#include "main.h"
#include "ap_powersave.h"

// =============================================================================
// 运行期 RF 校准调度
//
// 构建期已把 rtl8721d_hal_init 里两处校准调用 NOP 掉（见 scripts/make_ota_bin.py），
// 这里用 SDK 自带的、带自旋锁的运行期入口补回校准。
//
// ---------------------------------------------------------------------------
// 实测结论（BW16 / RTL8720DN，SoftAP 占空比休眠）
// ---------------------------------------------------------------------------
//   resumeSoftAP() 分段计时：
//     打补丁前：ips_leave = 142 ms, resume_softap = 4 ms, remount_beacon = 110 ms（合计 256）
//     打补丁后：ips_leave =  32 ms, resume_softap = 4 ms, remount_beacon = 153 ms（合计 189）
//   ips_leave 单项下降 110 ms（-77%），整条唤醒链路下降 67 ms。
//
//   剩下的 32 ms 是 ROM 里的 RF/BB 寄存器表加载（PHY_RFConfig8721D ->
//   odm_config_rf_reg_8721d，每条 1us，遇到 4094 标记额外 50 ms），代码在 ROM
//   里，无法 patch，只能接受。
//
// ---------------------------------------------------------------------------
// 为什么可以这样做
// ---------------------------------------------------------------------------
//   IQK / LC 的结果保存在 dm（adapter->HalData + 0x23C8）里，位于 SRAM，
//   跨 ips_enter / ips_leave 保留，不会被清掉。
//   证据：rtl8721d_hal_init 的顺序是「先校准、后 rtl8721d_phy_init_haldm
//   （内部 odm_dm_init）」，如果 odm_dm_init 会清这些表，原来的流程早就崩了。
//   所以没必要每次唤醒都重算，漂移主要跟温度/信道走，按时间触发足够。
//
// ---------------------------------------------------------------------------
// 踩过的坑（改这里之前务必看）
// ---------------------------------------------------------------------------
//   1. 【必须】不能在射频挂起时校准。DUTY_SLEEP 期间 softAP 已挂起、驱动关了 RF，
//      此时访问 BB/RF 会挂死并触发看门狗复位（表现为睡眠中整机重启）。
//      所以 rfCalTick() 里先判 apPowerSaveIsSuspended()。
//   2. 不能用 apPowerSaveHold() 来保证射频可用 —— 它在挂起时会调 enterApOn()
//      把 AP 整个拉起来，为了校准而唤醒整机，得不偿失。
//   3. rfCalTick() 与 apPowerSaveTick() 同在 loop() 线程串行执行，
//      判一次状态即可，不需要加锁，也不存在校准中途被挂起的竞态。
//   4. 两个接口可能共享同一个 dm。实测 dm0 == dm1 == 0x10045A88，
//      所以循环里要去重，否则 IQK 会白算两遍。
//   5. 不要用 phy_iq_calibrate_8721d 裸 worker 做周期校准，
//      用 halrf_iqk_trigger / halrf_lck_trigger —— 它们带自旋锁和 busy 标志，
//      和驱动 watchdog 走的是同一个入口。
// =============================================================================

extern "C" {
// 布局与 osdep/freertos/wrapper.h 中的 Rltk_wlan_t 一致（2 个元素共 0x38 字节）
typedef struct {
    void *dev;
    void *skb;
    unsigned int tx_busy;
    unsigned int rx_busy;
    unsigned char enable;
    unsigned char mac[6];
    void *netif_rx_sema;
} RfCalRltkWlanInfo;

extern RfCalRltkWlanInfo rltk_wlan_info[2];

// 带自旋锁 + busy 标志的运行期入口，驱动 watchdog 走的也是这两个
void halrf_iqk_trigger(int dm);
void halrf_lck_trigger(int dm);

// SYN 校准 part2（LCK 轮询 + x2k）。SDK 没有对应的带锁包装，
// 冷启动时按 rtl8721d_hal_init 的原始方式直接调用
void phy_syn_calibrate_part2_8721d(int *dm);

// BB 寄存器读写。反汇编确认签名：
//   odm_set_bb_reg(dm, addr, mask, val) -> rtw_hal_write_bbreg(*(dm), addr, mask, val)
//   odm_get_bb_reg(dm, addr, mask)      -> rtw_hal_read_bbreg(*(dm), addr, mask)
void odm_set_bb_reg(int *dm, unsigned int addr, unsigned int mask, unsigned int val);
unsigned int odm_get_bb_reg(int *dm, unsigned int addr, unsigned int mask);

// SDK 闭源 lib_wlan.a 导出符号：用于在混杂监听期间对齐 sitesurvey_cmd_hdl 的基带增益与 PHYDM 开关
void odm_write_dig(int *dm, uint8_t igi);
int rtw_phydm_ability_ops(void *padapter, int ops, uint32_t ability);
int rtw_odm_adaptivity_needed(void *padapter);

// RF 寄存器读写。RF 与 BB 是两套地址空间，比 BB 多一个 path 参数：
//   odm_set_rf_reg(dm, path, addr, mask, val) -> rtw_hal_write_rfreg(adapter, path, addr, mask, val)
//   odm_get_rf_reg(dm, path, addr, mask)      -> rtw_hal_read_rfreg(adapter, path, addr, mask)
// 注意 odm_set_rf_reg 内部每条写完会 ODM_delay_us(2)，别在中断里调。
void odm_set_rf_reg(int *dm, unsigned int path, unsigned int addr, unsigned int mask, unsigned int val);
unsigned int odm_get_rf_reg(int *dm, unsigned int path, unsigned int addr, unsigned int mask);
}

// adapter 结构里的 HalData 指针偏移 / HalData 里 phydm(dm) 的偏移
// 与 rtw_hal_dpk_off、rtl8721d_hal_init 里的取值方式一致
static const uint32_t RF_CAL_OFF_HALDATA = 0x20C8;
static const uint32_t RF_CAL_OFF_PHYDM   = 0x23C8;

static uint32_t s_lastMs   = 0;
static uint32_t s_dueMs    = 0;
static uint32_t s_lastCost = 0;
static bool     s_ready    = false;

// 按 SDK 内部的指针链取 adapter / dm：rltk_wlan_info[idx].dev->priv->padapt->HalData + 0x23C8
// （与 rtw_hal_dpk_off / rtl8721d_hal_init 内部的取值方式一致）
void *rfCalGetWlanAdapter(int idx) {
    if (idx < 0 || idx >= 2) return nullptr;

    void *dev = rltk_wlan_info[idx].dev;
    if (!dev) return nullptr;

    void *priv = *(void **)((unsigned char *)dev + 16);   // struct net_device::priv
    if (!priv) return nullptr;

    return *(void **)priv;                                 // rtw_netdev_priv_indicator::padapt
}

int rfCalGetWlanDm(int idx) {
    void *adapter = rfCalGetWlanAdapter(idx);
    if (!adapter) return 0;

    uint32_t hal = *(uint32_t *)((unsigned char *)adapter + RF_CAL_OFF_HALDATA);
    if (hal < 0x10000000) return 0;                        // 明显不是 SRAM 指针，放弃

    return (int)(hal + RF_CAL_OFF_PHYDM);
}

static int rfCalDmOf(int idx) {
    return rfCalGetWlanDm(idx);
}

bool rfCalReady() {
    return s_ready;
}

uint32_t rfCalLastCostMs() {
    return s_lastCost;
}

// dm 内部偏移（均从 phy_iq_calibrate_8721d / halrf_* 的反汇编反推）
static const uint32_t RF_CAL_OFF_CMN_INFO   = 0x4C4;   // halrf_cmn_info 标志 word
static const uint32_t RF_CAL_OFF_IQK_MATRIX = 3052;    // 当前 IQK 矩阵 4 个 dword
static const uint32_t RF_CAL_OFF_IQK_CH_TAB = 3116;    // 每信道表，跨度 104 字节，首字节为有效性

void rfCalDumpState(const char *tag) {
    int dms[2] = { rfCalDmOf(0), rfCalDmOf(1) };

    for (int idx = 0; idx < 2; idx++) {
        int dm = dms[idx];
        if (!dm) continue;
        if (idx == 1 && dms[1] == dms[0]) continue;   // 共享 dm 时只打一次

        const unsigned char *p = (const unsigned char *)dm;
        uint32_t cmn = *(const uint32_t *)(p + RF_CAL_OFF_CMN_INFO);
        const uint32_t *m = (const uint32_t *)(p + RF_CAL_OFF_IQK_MATRIX);

        Serial.print("[RFCal] state[");
        Serial.print(tag);
        Serial.print("] dm=0x");
        Serial.print((unsigned int)dm, HEX);
        Serial.print(" cmn=0x");
        Serial.print(cmn, HEX);
        Serial.print(" iqk=[");
        for (int k = 0; k < 4; k++) {
            Serial.print(m[k], HEX);
            if (k != 3) Serial.print(",");
        }
        Serial.print("] valid=[");
        for (int ch = 0; ch < 4; ch++) {
            Serial.print(p[RF_CAL_OFF_IQK_CH_TAB + 104 * ch] ? 1 : 0);
            if (ch != 3) Serial.print(",");
        }
        Serial.println("]");
    }
}

// ---------------------------------------------------------------------------
// 写寄存器时的值对齐规则（踩过一次坑，务必先看）
// ---------------------------------------------------------------------------
// odm_set_bb_reg(dm, addr, mask, val) / odm_set_rf_reg(dm, path, addr, mask, val) 里的 val
// 是**右对齐的字段值**，不是已经移位好的 32 位字：
//     phy_path_a_iqk 里  odm_set_bb_reg(dm, 0xE28, 0x40000000, 1)   ← 传 1，不是 0x40000000
//     fill_iqk_matrix    odm_set_bb_reg(dm, 0x0C94, 0xF0000000, r3) ← r3 是 0..15 的裸半字节
//     phy_path_a_iqk 里  odm_set_rf_reg(dm, 0, 0xDE, 0x10000, 1)
// 所以写回时必须把快照值右移到最低位。第一版直接传了 `snap & mask`，实测后果是
// `0xB00` 的 IQK 使能位被写 0（0x80 << 7 & 0x80 == 0），以及 RF 0x08 的增益字段被清零。
//
// 推论：一张表里一个 mask 只能覆盖**一段连续位**（非连续掩码没法用右对齐值表达），
// 所以代码里 0xC4C / 0xDE / 0x08 都被拆成了多条。
static unsigned int rfCalMaskShift(unsigned int mask) {
    unsigned int shift = 0;
    if (!mask) return 0;
    while (!(mask & 1u)) {
        mask >>= 1;
        shift++;
    }
    return shift;
}

// ---------------------------------------------------------------------------
// IQK 影响到的 BB 寄存器清单
// ---------------------------------------------------------------------------
// 由 scripts/extract_iqk_bb_regs.py 从 application.axf 提取后人工补全覆盖 IQK 调用链
// （phy_iq_calibrate_8721d / phy_path_a_iqk / phy_path_a_rx_iqk / fill_iqk_matrix /
//   set_iqk_matrix）上所有 odm_set_bb_reg 的目标地址。
//
// !!! 脚本只认 `bl`，会漏掉 `b.w` 尾调用 !!!
//   历史上因此漏了 0x0CA0（整条）和 0x0C4C 的 bit24，两处已按反汇编手工补回。
//   重跑脚本时看到 0x0CA0 消失不要"修回去"，先修脚本的匹配正则。
//
// 表的顺序 == 写回顺序，必须和真实 IQK 的落笔顺序一致：
//   phy_path_a_fill_iqk_matrix_8721d_part_0 先把 BB 0xE28[30] 拉高，再写 0xB40，写完拉低；
//   然后才写 0xE20 / 0xC14 / 0xCA0；0xB00 的 IQK 使能位（bit7）必须留到最后。
static const struct RfCalBbReg {
    unsigned short addr;
    unsigned int   mask;
    unsigned char  inPulse;   // 1 = 必须在 BB 0xE28 bit30 的写窗口内下发
} RF_CAL_BB_REGS[] = {
    // ---- 写窗口内：TX IQK 结果 ----
    { 0x0B40, 0x000003FFu, 1 },
    // ---- 写窗口外 ----
    { 0x0E20, 0x000003FFu, 0 },   // TX IQK 结果（bit9 是符号位）
    { 0x0C14, 0x0000FFFFu, 0 },   // RX IQK 结果：低 10 位 + bit15:10 两张子表
    { 0x0CA0, 0xF0000000u, 0 },   // matrix[3] 的 bit[9:6] —— 原清单漏项
    { 0x0C80, 0xFFFFFFFFu, 0 },   // IQK 主矩阵；热跟踪 set_iqk_matrix 也写这里
    { 0x0C94, 0xF0000000u, 0 },   // IQK 结果索引
    // 0xC4C 的三个标志位不连续（31 / 29 / 24），必须拆开写
    { 0x0C4C, 0x80000000u, 0 },   // fill_iqk_matrix
    { 0x0C4C, 0x20000000u, 0 },   // fill_iqk_matrix
    { 0x0C4C, 0x01000000u, 0 },   // set_iqk_matrix_8721d —— 原清单漏的 bit24
    { 0x0874, 0xFFFFFFFFu, 0 },
    { 0x088C, 0xFFFFFFFFu, 0 },
    { 0x0C04, 0xFFFFFFFFu, 0 },
    { 0x0C08, 0xFFFFFFFFu, 0 },
    { 0x0E30, 0xFFFFFFFFu, 0 },
    { 0x0E34, 0xFFFFFFFFu, 0 },
    { 0x0E38, 0xFFFFFFFFu, 0 },
    { 0x0E3C, 0xFFFFFFFFu, 0 },
    { 0x0E40, 0xFFFFFFFFu, 0 },   // 值由 IQK 实测结果（0xE94/0xE9C）拼装，不能写死
    { 0x0E44, 0xFFFFFFFFu, 0 },
    { 0x0E48, 0xFFFFFFFFu, 0 },
    { 0x0E4C, 0xFFFFFFFFu, 0 },
    { 0x0E70, 0xFFFFFFFFu, 0 },
    { 0x0B00, 0x00000080u, 0 },   // IQK 使能位，必须最后写
};

#define RF_CAL_BB_REG_COUNT ((int)(sizeof(RF_CAL_BB_REGS) / sizeof(RF_CAL_BB_REGS[0])))

// BB 0xE28 bit30：fill_iqk_matrix 在写 0xB40 前后拉高/拉低，是"结果写入窗口"
static const unsigned int RF_CAL_BB_IQK_WIN_ADDR = 0x0E28;
static const unsigned int RF_CAL_BB_IQK_WIN_BIT  = 0x40000000u;

// ---------------------------------------------------------------------------
// IQK 影响到的 RF 寄存器清单
// ---------------------------------------------------------------------------
// 原实现完全没覆盖 RF 域。地址取自 IQK 链上所有 odm_set_rf_reg 调用的并集：
//   phy_iq_calibrate_8721d       : 0x00 0x1A（写 0x40004 后原样还原）
//   phy_path_a_iqk_8721d         : 0xDE 0xEE 0x56 0x01 0x08
//   phy_path_a_rx_iqk_8721d      : 0xDE 0x56 0xEF 0x33 0x3E 0x3F
//
// ★ 故意不纳入三类：
//   1) 0x00 / 0x1A —— IQK 只是"读出来再写回去"，净零；且实测 bit11 / bit17 是只读位，
//      写了也读不回原值（`verify` 恒报不一致）。hal_init 也不重刷它们，无需恢复。
//   2) 0x33 / 0x3E / 0x3F —— **信道相关**（radioa 里按信道写了 688 条，wext_set_channel
//      也会重刷），且只在 `dm+0x51 > 1`（多 RF path）分支里写在 RX 侧（LNA 增益 / RX ADC）。
//      把快照里的旧信道值写回去 = 把 RF 拉回错误信道，比不恢复更糟。信道相关一律交给驱动。
//   3) 0xEF 的 bit19 与 0xDE 的 bit16/18 是单 bit，已拆成多条。
//
// 剩下这几个与信道无关；其中 0x08 / 0x56 / 0xDE 不在 radioa / radioa_33v_ext 任何一张表里，
// hal_init 根本不重刷，IQK 留下的值天然跨 IPS 存活；纳入快照只是为了位级一致。
static const struct RfCalRfReg {
    unsigned char path;
    unsigned char addr;
    unsigned int  mask;
} RF_CAL_RF_REGS[] = {
    { 0, 0x08, 0x000FC000u },   // RX 增益子表（高位段）
    { 0, 0x08, 0x000003F0u },   // RX 增益子表（低位段）
    { 0, 0x01, 0x00000004u },
    { 0, 0x56, 0x00000FFFu },   // TX/RX IQK 模式选择，单 path 终值 0x16A
    { 0, 0xDE, 0x00010000u },   // LNA
    { 0, 0xDE, 0x00040000u },   // ADC
    { 0, 0xEE, 0x00040000u },
    { 0, 0xEF, 0x00080000u },
};

#define RF_CAL_RF_REG_COUNT ((int)(sizeof(RF_CAL_RF_REGS) / sizeof(RF_CAL_RF_REGS[0])))

// BB 快照存"整字 & mask"（原样，未移位）；RF 快照存 getter 返回的右对齐字段值。
static unsigned int s_bbSnap[RF_CAL_BB_REG_COUNT];
static unsigned int s_rfSnap[RF_CAL_RF_REG_COUNT];
static bool         s_bbSnapValid = false;
static bool         s_rfSnapValid = false;

// 回读校验的日志节流：完整唤醒路径打印前 N 次，最小唤醒路径单独一份预算
#ifndef RF_CAL_VERIFY_PRINTS
#define RF_CAL_VERIFY_PRINTS 9
#endif
#ifndef RF_CAL_VERIFY_PRINTS_MINWAKE
#define RF_CAL_VERIFY_PRINTS_MINWAKE 3
#endif
static int s_verifyLeft = RF_CAL_VERIFY_PRINTS;
static int s_verifyLeftMinWake = RF_CAL_VERIFY_PRINTS_MINWAKE;

void rfCalSnapshotBb() {
    int dm = rfCalDmOf(0);
    s_bbSnapValid = false;
    s_rfSnapValid = false;
    if (!dm) return;

    for (int i = 0; i < RF_CAL_BB_REG_COUNT; i++) {
        unsigned int v = odm_get_bb_reg((int *)dm, RF_CAL_BB_REGS[i].addr, 0xFFFFFFFFu);
        s_bbSnap[i] = v & RF_CAL_BB_REGS[i].mask;
    }
    s_bbSnapValid = true;

    for (int i = 0; i < RF_CAL_RF_REG_COUNT; i++) {
        // 注意：getter 返回的是右对齐字段值，这里不能再 & mask（会把字段抹成 0）
        s_rfSnap[i] = odm_get_rf_reg((int *)dm, RF_CAL_RF_REGS[i].path,
                                     RF_CAL_RF_REGS[i].addr, RF_CAL_RF_REGS[i].mask);
    }
    s_rfSnapValid = true;
}

// A/B 对照开关：设为 0 时完全不写回寄存器，等价于"没有快照/恢复这层优化"的基线。
// 只用于配合 RF_CAL_NOP=0（不打补丁）做对照实验，正常固件必须保持 1。
#ifndef RF_CAL_RESTORE_ENABLE
#define RF_CAL_RESTORE_ENABLE 1
#endif

void rfCalRestoreBb() {
    if (!RF_CAL_RESTORE_ENABLE) return;

    int dm = rfCalDmOf(0);
    if (!dm) return;

    if (!s_bbSnapValid && !s_rfSnapValid) {
        static bool warned = false;
        if (!warned) {
            Serial.println("[RFCal] restore skipped: no valid snapshot");
            warned = true;
        }
        return;
    }

    if (s_bbSnapValid) {
        // 1) 开写窗口，下发必须在窗口内的那部分（0xB40）
        odm_set_bb_reg((int *)dm, RF_CAL_BB_IQK_WIN_ADDR, RF_CAL_BB_IQK_WIN_BIT, 1);
        for (int i = 0; i < RF_CAL_BB_REG_COUNT; i++) {
            if (!RF_CAL_BB_REGS[i].inPulse) continue;
            odm_set_bb_reg((int *)dm, RF_CAL_BB_REGS[i].addr, RF_CAL_BB_REGS[i].mask,
                           s_bbSnap[i] >> rfCalMaskShift(RF_CAL_BB_REGS[i].mask));
        }
        odm_set_bb_reg((int *)dm, RF_CAL_BB_IQK_WIN_ADDR, RF_CAL_BB_IQK_WIN_BIT, 0);

        // 2) 关窗口，下发其余寄存器（顺序即真实 IQK 的落笔顺序，0xB00 在最后）
        for (int i = 0; i < RF_CAL_BB_REG_COUNT; i++) {
            if (RF_CAL_BB_REGS[i].inPulse) continue;
            odm_set_bb_reg((int *)dm, RF_CAL_BB_REGS[i].addr, RF_CAL_BB_REGS[i].mask,
                           s_bbSnap[i] >> rfCalMaskShift(RF_CAL_BB_REGS[i].mask));
        }
    }

    if (s_rfSnapValid) {
        // RF 快照已是右对齐字段值，直接下发
        for (int i = 0; i < RF_CAL_RF_REG_COUNT; i++) {
            odm_set_rf_reg((int *)dm, RF_CAL_RF_REGS[i].path, RF_CAL_RF_REGS[i].addr,
                           RF_CAL_RF_REGS[i].mask, s_rfSnap[i]);
        }
    }
}

// 回读校验：把当前 BB/RF 与快照逐项比对，打印前几处不一致。
// 用途 —— 判断"恢复到底有没有落地"，以及"恢复之后是否又被后面的流程冲掉"。
// 只读不写。两个入口各有独立预算：
//   rfCalVerify()         —— 完整唤醒（resumeSoftAP）路径，前几次唤醒打印
//   rfCalVerifyMinWake()  —— 攻击最小唤醒路径，只在开机头 3 次调用里打印，
//                            避免长期拖慢 attack（33 次寄存器读 ≈ 百微秒级）
static int rfCalVerifyImpl(const char *tag) {
    int dm = rfCalDmOf(0);
    if (!dm) return 0;

    int bad = 0;
    int printed = 0;

    if (s_bbSnapValid) {
        for (int i = 0; i < RF_CAL_BB_REG_COUNT; i++) {
            unsigned int cur = odm_get_bb_reg((int *)dm, RF_CAL_BB_REGS[i].addr, 0xFFFFFFFFu)
                               & RF_CAL_BB_REGS[i].mask;
            if (cur == s_bbSnap[i]) continue;
            bad++;
            if (printed < 4) {
                Serial.print("[RFCal] verify[");
                Serial.print(tag);
                Serial.print("] BB ");
                Serial.print(RF_CAL_BB_REGS[i].addr, HEX);
                Serial.print(" cur=0x");
                Serial.print(cur, HEX);
                Serial.print(" snap=0x");
                Serial.println(s_bbSnap[i], HEX);
                printed++;
            }
        }
    }

    if (s_rfSnapValid) {
        for (int i = 0; i < RF_CAL_RF_REG_COUNT; i++) {
            // getter 返回右对齐字段值，和快照同口径，不要再 & mask
            unsigned int cur = odm_get_rf_reg((int *)dm, RF_CAL_RF_REGS[i].path,
                                              RF_CAL_RF_REGS[i].addr, RF_CAL_RF_REGS[i].mask);
            if (cur == s_rfSnap[i]) continue;
            bad++;
            if (printed < 4) {
                Serial.print("[RFCal] verify[");
                Serial.print(tag);
                Serial.print("] RF ");
                Serial.print(RF_CAL_RF_REGS[i].addr, HEX);
                Serial.print(" cur=0x");
                Serial.print(cur, HEX);
                Serial.print(" snap=0x");
                Serial.println(s_rfSnap[i], HEX);
                printed++;
            }
        }
    }

    Serial.print("[RFCal] verify[");
    Serial.print(tag);
    if (bad == 0) {
        Serial.println("] ok");
    } else {
        Serial.print("] ");
        Serial.print(bad);
        Serial.println(" mismatch");
    }
    return bad;
}

int rfCalVerify(const char *tag) {
    if (s_verifyLeft <= 0) return 0;
    s_verifyLeft--;
    return rfCalVerifyImpl(tag);
}

int rfCalVerifyMinWake() {
    if (s_verifyLeftMinWake <= 0) return 0;
    s_verifyLeftMinWake--;
    return rfCalVerifyImpl("min-wake");
}

void rfCalRunNow() {
    int dm0 = rfCalDmOf(0);
    int dm1 = rfCalDmOf(1);

    if (!dm0 && !dm1) {
        s_ready = false;
        return;
    }

    uint32_t t0 = millis();

    // LC 与 IQK 分别是两个独立校准，逐个 adapter 处理
    for (int i = 0; i < 2; i++) {
        int dm = (i == 0) ? dm0 : dm1;
        if (!dm) continue;
        if (i == 1 && dm1 == dm0) continue;   // 两个接口共享同一个 dm，不必重复算
        halrf_lck_trigger(dm);
        halrf_iqk_trigger(dm);
    }

    s_lastCost = millis() - t0;
    s_lastMs   = millis();
    s_ready    = true;
    s_dueMs    = s_lastMs + RF_CAL_INTERVAL_MS;

    // IQK 刚把新结果写进 BB/RF，立刻重新抓一份快照。
    // 这样"快照 == 最近一次 IQK 的终态"这条不变式恒成立，唤醒时写回不会被
    // 上一轮周期校准的旧值覆盖。
    rfCalSnapshotBb();
}

void rfCalInit() {
    int dm0 = rfCalDmOf(0);
    int dm1 = rfCalDmOf(1);

    if (!dm0 && !dm1) {
        Serial.println("[RFCal] init skipped: adapter not ready");
        return;
    }

    uint32_t t0 = millis();

    // 冷启动补做：此时刚过 wifi_on，射频状态与 rtl8721d_hal_init 内部一致。
    // 顺序为 LC 触发 -> SYN part2（内部 poll LCK 完成 + x2k）-> IQK
    for (int i = 0; i < 2; i++) {
        int dm = (i == 0) ? dm0 : dm1;
        if (!dm) continue;
        if (i == 1 && dm1 == dm0) continue;   // 两个接口共享同一个 dm，不必重复算
        halrf_lck_trigger(dm);                 // 触发 LC，part2 里的 poll 才有意义
        phy_syn_calibrate_part2_8721d((int *)dm);
        halrf_iqk_trigger(dm);
    }

    s_lastCost = millis() - t0;
    s_lastMs   = millis();
    s_ready    = true;
    s_dueMs    = s_lastMs + RF_CAL_INTERVAL_MS;

    Serial.print("[RFCal] initial calibration done in ");
    Serial.print(s_lastCost);
    Serial.print(" ms, interval=");
    Serial.print((unsigned long)RF_CAL_INTERVAL_MS);
    Serial.print("ms, dm0=0x");
    Serial.print((unsigned int)dm0, HEX);
    Serial.print(", dm1=0x");
    Serial.println((unsigned int)dm1, HEX);

    rfCalDumpState("boot");   // 基准快照：后续与 "resume" 对比

    // 冷启动这轮校准的结果立即入库，第一次休眠就能用上
    rfCalSnapshotBb();
}

void rfCalTick() {
    if (!s_ready) return;
    if ((int32_t)(millis() - s_dueMs) < 0) return;

    // softAP 挂起期间驱动已经关掉 RF，此时访问 BB/RF 会挂死并触发看门狗复位。
    // 本函数与 apPowerSaveTick() 同在 loop() 线程串行执行，判一次状态即可，无需加锁。
    if (apPowerSaveIsSuspended()) {
        return;
    }

    Serial.print("[RFCal] periodic start, state=");
    Serial.println(apPowerSaveStateName());

    rfCalRunNow();

    Serial.print("[RFCal] periodic calibration ");
    Serial.print(s_lastCost);
    Serial.println(" ms");
}

void PromiscScanGainGuard::capture() {
    adapter_ = rfCalGetWlanAdapter(0);
    dm_ = (int *)rfCalGetWlanDm(0);
    if (!adapter_ || !dm_) return;

    saved_igi_ = (uint8_t)odm_get_bb_reg(dm_, 0xC50u, 0x7Fu);
    saved_ability_ = (uint32_t)rtw_phydm_ability_ops(adapter_, ABILITY_GET, 0);
    captured_ = true;
}

void PromiscScanGainGuard::apply() {
    if (!captured_) return;

    // 关闭全部 PHYDM 动态调节（如 DIG / CCK_PD），若区域需要则仅保留 adaptivity (0x2000)
    rtw_phydm_ability_ops(adapter_, ABILITY_CLEAR_ALL, 0);
    uint32_t active_ability = 0;
    if (rtw_odm_adaptivity_needed(adapter_)) {
        active_ability = ODM_BB_ADAPTIVITY;
        rtw_phydm_ability_ops(adapter_, ABILITY_SET_BITS, active_ability);
    }

    // 直接调用 odm_write_dig 更新 0xC50/0x850 与 cur_ig_value，避免覆盖 SetHwReg(0x34) 的内部备份
    odm_write_dig(dm_, SCAN_INITIAL_GAIN);
    applied_ = true;

    if (verbose_) {
        Serial.print("[SNIFF] Scan gain applied: igi 0x");
        Serial.print(saved_igi_, HEX);
        Serial.print(" -> 0x");
        Serial.print(SCAN_INITIAL_GAIN, HEX);
        Serial.print(", ability 0x");
        Serial.print(saved_ability_, HEX);
        Serial.print(" -> 0x");
        Serial.println(active_ability, HEX);
    }
}

void PromiscScanGainGuard::restore() {
    if (!applied_) return;
    applied_ = false;

    rtw_phydm_ability_ops(adapter_, ABILITY_SET, saved_ability_);
    odm_write_dig(dm_, saved_igi_);

    if (verbose_) {
        Serial.print("[SNIFF] Scan gain restored: igi=0x");
        Serial.print(saved_igi_, HEX);
        Serial.print(", ability=0x");
        Serial.println(saved_ability_, HEX);
    }
}
