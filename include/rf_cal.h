#pragma once
#include <Arduino.h>

/**
 * @file rf_cal.h
 * @brief 运行期射频校准调度
 *
 * 背景：
 *   scripts/make_ota_bin.py 在构建期把 rtl8721d_hal_init 里两处校准调用改成了 NOP：
 *     - phy_syn_calibrate_part2_8721d（内含 phy_poll_lck_8721d，最多 51ms 轮询）
 *     - phy_iq_calibrate_8721d（每次约 34ms）
 *   这两处原本每次 IPS 唤醒都要重跑一遍，合计约占 ips_leave 142ms 的绝大部分。
 *
 * 之所以能这样做：
 *   IQK/LC 的结果保存在 dm（adapter->HalData + 0x23C8）里，位于 SRAM，
 *   跨 ips_enter/ips_leave 保留，不会被清掉。所以没必要每次唤醒都重算。
 *
 * 本模块负责补回校准：
 *   - rfCalInit()：冷启动后调一次，补做被 NOP 掉的首次校准
 *   - rfCalTick()：loop() 中调用，按间隔重算，保证温度/信道漂移被跟踪
 *
 * 实测效果：ips_leave 142ms -> 32ms（-77%），唤醒链路 256ms -> 189ms。
 * 实现细节与踩过的坑（尤其是「不能在射频挂起时校准」）见 src/rf_cal.cpp 头部注释。
 */

// 周期校准间隔（毫秒）。睡眠频繁时不必每次唤醒都校准，按时间触发即可
#ifndef RF_CAL_INTERVAL_MS
#define RF_CAL_INTERVAL_MS 360000UL
#endif

/** 冷启动后调用一次：补做首次 IQK / SYN 校准 */
void rfCalInit();

/** loop() 中调用：到点则触发一次周期校准 */
void rfCalTick();

/** 立即执行一次校准（调试用） */
void rfCalRunNow();

/** 最近一次校准耗时（ms）；0 表示尚未执行过 */
uint32_t rfCalLastCostMs();

/** 是否已成功取到校准上下文（dm） */
bool rfCalReady();

/** 获取指定接口索引（0=wlan0, 1=wlan1）的驱动 adapter 指针，未就绪返回 nullptr */
void *rfCalGetWlanAdapter(int idx);

/** 获取指定接口索引对应的 phydm 上下文指针（强转为 int），未就绪返回 0 */
int rfCalGetWlanDm(int idx);

/**
 * 打印 dm 里的校准状态快照，用于确认跨 IPS 是否留存。
 * 内容包括：halrf_cmn_info 标志位、当前 IQK 矩阵、每信道表有效性字节。
 * @param tag 日志前缀标识，如 "boot" / "suspend" / "resume"
 */
void rfCalDumpState(const char *tag);

/**
 * 快照 IQK 写过的 BB + RF 寄存器（进入休眠前调用，IQK 跑完也会自动调一次）。
 *
 * 背景：IQK 的补偿系数既存在 dm 里，也写进 BB/RF 寄存器。dm 里的数据跨 IPS 保留，
 * 但 BB/RF 寄存器在 ips_leave 的 PHY 重初始化中被表默认值重刷。所以休眠前存一份，
 * 唤醒后写回，即可避免重算那 96~106ms 的 IQK。
 *
 * 覆盖范围（静态核实，见 src/rf_cal.cpp 里的表注释）：
 *   BB 22 条：0x0874/0x088C/0x0B00/0x0B40/0x0C04/0x0C08/0x0C14/0x0C4C(3 条)/
 *            0x0C80/0x0C94/0x0CA0/0x0E20/0x0E30~0x0E4C(7 个)/0x0E70
 *   RF 6 个地址 / 8 条：0x01/0x08(2 条)/0x56/0xDE(2 条)/0xEE/0xEF（path 0）
 *
 * 注意：odm_set_bb_reg / odm_set_rf_reg 的 val 是**右对齐字段值**（掩码定位域，值给域内容），
 * 写回前必须把快照右移；一个 mask 只能覆盖一段连续位，所以 0xC4C/0xDE/0x08 拆成了多条。
 */
void rfCalSnapshotBb();

/** 唤醒后把快照写回 BB + RF（必须在 ips_leave 之后、发包之前调用） */
void rfCalRestoreBb();

/**
 * 回读校验：把当前寄存器与快照逐项比对，打印前几处不一致。
 * 只读不写，用于判断"恢复没落地"还是"恢复后被冲掉"。
 * @return 不一致项数量（0 = 完全一致）
 */
int rfCalVerify(const char *tag);

/** 同上，但走独立预算（只在前 3 次最小唤醒里打印，不拖慢攻击路径） */
int rfCalVerifyMinWake();

/**
 * 混杂模式期间对齐内置 AP 扫描的基带增益（IGI=0x1E）与 PHYDM 动态调节开关，
 * 并在退出监听后立即恢复扫描前的 IGI 与 support_ability。
 */
class PromiscScanGainGuard {
public:
    explicit PromiscScanGainGuard(bool verbose = true) : verbose_(verbose) {}
    ~PromiscScanGainGuard() { restore(); }
    PromiscScanGainGuard(const PromiscScanGainGuard&) = delete;
    PromiscScanGainGuard& operator=(const PromiscScanGainGuard&) = delete;

    // 必须在 wifi_set_promisc(ENABLE) 之前调用：promisc_set_enable 会把 0xC50 改写为 0x30
    void capture();

    // 在 wifi_set_promisc(ENABLE) 成功后调用：复现 sitesurvey_cmd_hdl 的增益设置
    void apply();

    // 必须在 wifi_set_promisc(DISABLE) 之后调用，避免被 promisc_set_enable(0) 的恢复逻辑覆盖
    void restore();

private:
    static constexpr int ABILITY_CLEAR_ALL = 0;
    static constexpr int ABILITY_SET_BITS  = 1;
    static constexpr int ABILITY_SET       = 5;
    static constexpr int ABILITY_GET       = 6;
    static constexpr uint32_t ODM_BB_ADAPTIVITY = 0x2000u;
    static constexpr uint8_t  SCAN_INITIAL_GAIN = 0x1Eu;

    void *adapter_ = nullptr;
    int *dm_ = nullptr;
    uint8_t saved_igi_ = 0x20u;
    uint32_t saved_ability_ = 0;
    bool captured_ = false;
    bool applied_ = false;
    bool verbose_ = true;
};
