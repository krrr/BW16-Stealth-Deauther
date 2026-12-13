# 射频校准唤醒优化与睡眠死锁排查总结

> 目标：缩短 BW16（RTL8720DN）SoftAP 占空比休眠的唤醒耗时，降低整体功耗并保证发包与长期睡眠稳定。  
> 现状：**已完成**。IQK 构建期补丁 + BB/RF 快照恢复、`wext_send_mgnt(..., 2)` 发包同步、以及 `SOCPS_SleepCG` 双核睡眠错位死锁修复均已合入并实机验证通过（`COM6` 无探针连续运行 >735s 零复位）。

---

## 1. 核心结论

### 1.1 耗时构成（实测，`resumeSoftAP()` 分段计时）

| 项 | 打补丁前 | `full` 模式 | `iqk` 模式（当前） |
| --- | --- | --- | --- |
| `ips_leave` | **142 ms** | 32 ms | **50 ms**（含 `fw_ready=0` 首次拉起；纯跳过 IQK ≈ 36 ms） |
| `resume_softap` | 4 ms | 4 ms | 11–39 ms |
| `remount_beacon` | 110 ms | 153 ms | 134–154 ms |
| 合计 | 256 ms | 189 ms | 195–245 ms |

反推耗时分布：**IQK（`phy_iq_calibrate_8721d`）≈ 96–106 ms**、`phy_syn_calibrate_part2_8721d` ≈ 4 ms、其余 ROM RF/BB 表加载 ≈ 32 ms。

> **说明**：`remount_beacon` 之所以占 134–154 ms，反编译 `start_bss_network` 确认其在切回 `MASTER` 时会设 `HalData[9045]=1` 并调用 `set_channel_bwmode → rtl8721d_handle_sw_chnl_and_set_bw → halrf_rf_k_connect_trigger → halrf_segment_iqk_trigger → phy_iq_calibrate_8721d`。因此完整 SoftAP 唤醒路径每次都会顺带重算一轮 IQK；真正依赖快照写回维持校准系数的是发包攻击的 `minimalRadioWake()` 路径。

### 1.2 三条被证伪的早期假设

1. **「DPK 是唤醒耗时的大头」——错。** `ips_leave` 路径不含 DPK，关掉 DPK 对唤醒耗时零影响。
2. **「校准数据在 `dm` 里会被清掉」——错。** `dm` 内存副本跨 IPS 完整留存（`state[boot/suspend/resume]` 一致），真正被清掉的是硬件寄存器：`ips_leave → rtl8721d_hal_init → PHY_BBConfig8721D` 会把 BB/RF 表整字重刷成默认值。
3. **「跳过 IQK 靠周期重算就行」——错。** 硬件寄存器被默认值覆盖后没有任何代码写回，表现为电流尖峰正常但对端解不出帧；必须通过**休眠前快照、唤醒后重放**恢复硬件状态。

---

## 2. 当前实现

### 2.1 文件地图

| 文件 | 职责 |
| --- | --- |
| `scripts/make_ota_bin.py` | 构建期把 `rtl8721d_hal_init` 里的 IQK `bl` 改成 `nop.n; nop.n`，生成 OTA 并同步回 tools 目录 |
| `scripts/extract_iqk_bb_regs.py` | 静态分析工具：提取 IQK 链上所有 `odm_set_bb_reg` 目标寄存器（支持 `bl/blx/b.w`） |
| `scripts/invalidate_ota2.py` | 用 `0x27` 只读探测 OTA2 镜像头签名，仅当它仍有效（= 当前从 2 号槽启动）才擦该页，否则跳过；擦后复读校验 |
| `scripts/check_flashed_image.py` | 读回板内 image2 校验和，核对 `.pio`、tools、板内镜像一致 |
| `scripts/serial_capture.py` | 串口抓包（支持 `--reset` RTS 复位） |
| `src/rf_cal.cpp` / `include/rf_cal.h` | 运行期校准调度（`360s`）+ BB/RF 快照恢复 + 读回校验 `rfCalVerify` |
| `src/ap_powersave.cpp` | 挂起前快照/唤醒后恢复、分块 Tickless 休眠、`SOCPS_SleepCG` 中断挂起拦截 |
| `src/attacker.cpp` | `minimalRadioWake()` 最小唤醒后补写回 `rfCalRestoreBb()` |
| `src/wifi_cust_tx.cpp` | `wext_send_mgnt(..., 2)` 同步等待管理帧 TX 完成 |
| `src/main.cpp` | 启动打印 `BOOT_Reason()`，`loop()` 中调用 `rfCalTick()` |

### 2.2 构建期补丁（`scripts/make_ota_bin.py`）

- **必须在链接后改 `km0_km4_image2.bin`**：`.xip_image2.text` 为只读可执行 flash，`bl` 带 `R_ARM_THM_CALL` 重定位且随构建变化，函数内部含大量 PC 相对跳转不能拷到 RAM 改；因此每次构建现场反汇编 `rtl8721d_hal_init` 并带前后各 4 字节上下文匹配唯一 `bl`（避免 `bl phy_poll_lck_8721d` 重码误伤）。
- **必须同步回 SDK tools 目录**：`upload_amebad.py` 烧录的是 `<Arduino_package>/ameba_d_tools_*/km0_km4_image2.bin`，post-action 已将打完补丁的成品同步回该目录；自查命令：`python scripts/check_flashed_image.py COM6`。
- **补丁模式开关**：默认 `RF_CAL_PATCH_MODE=iqk`（保留 part2 仅跳 IQK）；`$env:RF_CAL_NOP="0"` 可完全关闭补丁（改模式后需先删 `.pio/build/bw16/application.axf` 触发重链接）。

### 2.3 运行期校准与快照/恢复（`src/rf_cal.cpp`）

- **取 `dm` 上下文**：`rltk_wlan_info[i].dev->priv->padapt -> *(uint32_t*)(adapter + 0x20C8) -> + 0x23C8`（两接口实测共享同一个 `dm`，循环去重）。
- **调用时机**：
  - `rfCalInit()`：`startAP()` 后补跑一次带锁校准（`halrf_lck_trigger` + `phy_syn_calibrate_part2` + `halrf_iqk_trigger`）；
  - `rfCalSnapshotBb()`：`suspendSoftAP()` 前快照；
  - `rfCalRestoreBb()`：`resumeSoftAP()`（`wifi_disable_powersave()` 后、`rltk_resume_softap()` 前）以及攻击路径 `minimalRadioWake()` 后各执行一次；
  - `rfCalTick()`：`loop()` 中按 `RF_CAL_INTERVAL_MS`（当前 360s）重算以跟踪温漂，射频挂起时跳过。
- **寄存器覆盖核实（BW16 / cut C 实测）**：
  - **BB 域**：`extract_iqk_bb_regs.py` 提取 23 个寄存器，排除净零项 `0x0C50` 与终值为 `0` 的 `0x0E28` 后，实际快照 **21 个寄存器 / 23 条**（含 `b.w` 尾调用 `0x0CA0` 与 `0x0C4C[24]`）。写入时必须保持语义顺序并在写 `0x0B40` 前后拉高/拉低 `0x0E28[30]` 写窗口，最后置位 `0x0B00[7] = 1`。其中 18 个被 `array_mp_8721d_phy_reg` 整字覆盖，3 个（`0xB00/0xB40/0xE20`）在 C-cut（`soc=2, dm+0x50=2`）被 `array_mp_8721d_cal_init` 覆盖。
  - **RF 域**：仅快照与信道无关的 **6 个地址 / 8 条**（`0x01 0x08 0x56 0xDE 0xEE 0xEF`）；排除净零只读位 `0x00/0x1A` 及信道相关的 `0x33/0x3E/0x3F`。
  - **右对齐规则**：`odm_set_bb_reg` / `odm_set_rf_reg` 的 `val` 必须右对齐（`snap >> __builtin_ctz(mask)`），不连续掩码必须拆分（如 `0xC4C` 拆 3 条、`0xDE` 拆 2 条、`0x08` 拆 2 条）。
  - **板载闭环读回（`rfCalVerify`）**：`verify[pre-restore]` 检出 14 处被 `hal_init` 覆盖 → `verify[post-restore] ok`（0 mismatch）→ `verify[min-wake] ok`（0 mismatch）。`post-remount` 偶见 `0xC14/0xE38/0xE40` 变化是因为 `remountSoftAPBeacon()` 内重跑了 IQK 算出新值，属正常行为。

---

## 3. 踩过的坑与工程注意事项

1. **射频挂起期间禁止校准**：`DUTY_SLEEP` 期间访问 BB/RF 会直接挂死触发 WDT，`rfCalTick()` 必须判 `!apPowerSaveIsSuspended()`；也不要用 `apPowerSaveHold()` 拉起整机。
2. **`minimalRadioWake()` 必须调用 `rfCalRestoreBb()`**：攻击最小唤醒路径不经过 `resumeSoftAP()`，漏调会导致发出的 deauth 帧对端无法解调。
3. **OTA2 抢启动与 tools 镜像未同步**：`BOOT_FLASH_OTA_Select()` 优先从 OTA2（`0x08106000`）启动，若板子曾 OTA 过需用 `scripts/invalidate_ota2.py COM6` 处理（脚本会先只读探测镜像头签名，OTA2 已失效时直接跳过擦除，不再无谓擦写 flash；`--check` 只报告状态，`--force` 强制擦）；烧录后建议用 `scripts/check_flashed_image.py COM6` 确认校验和。
4. **`application.axf` 不带补丁**：补丁只打在 `km0_km4_image2.bin` / `ota_all.bin` 上。

---

## 4. 补丁引入的故障排查与最终修复（2026-11-25 闭环）

打完跳过 IQK 补丁后出现了两个一度看似“玄学”的故障：**发包偶发无电流尖峰**与**约 4 分钟 `KM4_WDG` 看门狗复位**。现已全部通过固件反编译与硬件取证查清根因并解决（**两者均非 IQK 寄存器漏抄所致**）。

### 4.1 发包偶发无电流尖峰

- **现象与功耗波形对比**：高速功耗分析仪（25 ms/格）抓到异常轮次唤醒后同样拉起了完整的 `~50 mA` 初始化与 `~75 mA` 射频接收平台（且 `~75 mA` 平台长达 ~17 ms、总唤醒 ~65 ms，比正常 ~55 ms 更长），但全程 PA 从未打开（0 个 `260 mA` TX 尖峰，5V 轨平坦）。
- **根因**：
  - `src/wifi_cust_tx.cpp` 原调用 `wext_send_mgnt(..., flags=0)` 只入队即返回；反编译 `rtw_send_mgnt` 确认**只有 `(flags & 2) != 0` 才会等待 TX 完成计数器递增（最多 20 ms）**。
  - 补丁把 `ips_leave` 缩到 50 ms 后，发包后几乎立刻进入切信道和 `minimalRadioSleep() → delay() → ips_enter()`：遇 CH6 CCA 忙退避时会被 `ROM_WIFI_FIFO_CLEARN_UP()` 清掉未发出的队列，或被 `rtw_pwr_wakeup` 撞上 2s `pwr_state_check_handler` 时返回 `-1` 静默丢帧。
- **修复**：`src/wifi_cust_tx.cpp` 改为 **`wext_send_mgnt(WLAN0_NAME, (char*)frame, length, 2)`**，仅在 `ret < 0` 时打印 `[TX] wext_send_mgnt failed`。
- **效果**：实机功耗尖峰恢复稳定，累计 >1,000 秒测试零失败返回。

### 4.2 约 4 分钟 `KM4_WDG` 死锁复位

- **为什么跳过 IQK 后才稳定在 ~253s 复现**：跳过 IQK 并非直接致死原因，但将 `ips_leave` 缩短 ~92 ms（142 → 50 ms）后，改变了唤醒、`AP_ON` 10s 窗口、驱动 2000 ms 定时器及 `suspendSoftAP()` 的相对相位，使第 4 轮休眠（**`~253.5s`**）高概率精准撞上挂起中断窗口（此前加上几句 `BKUP_Write` 探针因改变了几微秒时序使问题暂时消失、删掉探针后立刻在 `253.49s` 稳定复现，即典型的 Heisenbug）。
- **两层 SDK 睡眠缺陷**：
  1. **缺口 1（此前已修复）**：`SOCPS_SleepCG()` 发 IPC 给 KM0 前会调 `pmu_set_max_sleep_time(0)` 清零；同一次 `delay()` 内若发生二次进睡未重装超时，KM0 不再唤醒 KM4。已在 `apPsWakeupHook()` 中重装 `SLEEP_REARM_MS`（50 ms）且在 `sleepTicklessChunk()` 传 `sleep_ms + 10` 裕量解决。
  2. **真正触发残余死锁的缺口 2（本次 `BKUP3` 取证实锤）**：
     - `test_min_bkup`（`prev BKUP3=0x3003DEEF`）确认死在 `sleepTicklessChunk()` 的 `delay(sleep_ms)` 内；
     - `forensic`（挂接 `NewVectorTable[3..6]` 与优先级 0 的 15s `TIMER2`，20 ms 实测计数 `0->656`）在 30.78s 卡死期间 Fault 与 `TIMER2` 均未进入；
     - `test_hook_bkup`（`0x3200EA7F`）与 `slot0_slot16`（`0x4303DDFB`，`slot 0` 卡在 `slot 1 rtl8721d_wlan_suspend/resume` 前、`slot 16` 在后）确认：**全部崩溃都发生在 `suspendSoftAP()` 后的首次 `sleepTicklessChunk()`，且 KM4 已在 `< 1 ms` 被挂起中断顶穿 `__wfe(); __wfe();` 并跑完了 `apPsWakeupHook()`（`0x43`）**。
     - **机理**（见 `rtl8721dlp_km4.c` 与 `vPortSuppressTicksAndSleep`）：KM4 发完 IPC `0x1F` 后因 NVIC 已有挂起中断（如 UART TX / WLAN 中断）`< 1 ms` 穿透 `__wfe()` 醒来；紧接着因 `sleepwakelock_timeout = TickCount + 2` 还不允许进 `SOCPS_SleepCG()`，空闲任务在下一微秒跌入 **`else { __wfi(); }` 分支（此时仍关着 `PRIMASK=1`）**。而慢一拍的 KM0 正停在 `km4_clock_gate()` 轮询 `BIT_KM4_SLEEP_STATUS`，看到 `__wfi()` 拉高该位便执行 `HSCLK_GATE_SEQ` 关掉 KM4 时钟（`SysTick` 与 `TIMER2` 全停）；之后 KM0 用 **`asm volatile ("sev")`** 唤醒——**`sev` 只唤醒 `__wfe()` 而不唤醒 `__wfi()`**，导致 KM4 永久卡死直至 30s `KM4_WDG` 复位。
- **最终修复（`src/ap_powersave.cpp`）**：
  1. `apPsSleepHook()` 进 `__wfe()` 前检查 `(NVIC->ISPR[0..1] & NVIC->ISER[0..1])`，只要存在已使能且挂起的中断就返回 `0` 中止本次 `SOCPS_SleepCG()`（不发 IPC 给 KM0），待开中断处理完毕后再睡；
  2. `suspendSoftAP()` 改为先 `rfCalSnapshotBb()` 与 `wifi_suspend_softap()`，最后再 `wifi_enable_powersave()`；
  3. `enterDutySleep()` / `enterScheduleOff()` 在 `Serial.flush()` 后加 `delay(2)` 等硬件 UART TX FIFO 发空。
- **验证结果**：去除全部诊断探针后烧录 `COM6`，连续实测 **>735 秒（12.25 分钟，完整跨过 `253s` 第 4 轮与两轮 `360s` 周期校准）零重启、0 条 `[TX]` 报错**。

---

## 5. 兜底回退与符号速查

**完全回退补丁（恢复 142 ms 原版）**：
```powershell
$env:RF_CAL_NOP="0"; Remove-Item .pio/build/bw16/application.axf; pio run
```

**常用符号**（查 `reference/application.axf.c`）：
- IQK 链：`phy_iq_calibrate_8721d` / `halrf_iqk_trigger` / `halrf_lck_trigger` / `phy_syn_calibrate_part2_8721d` / `phy_path_a_fill_iqk_matrix_8721d_part_0` / `set_iqk_matrix_8721d` / `odm_set_bb_reg` / `odm_set_rf_reg` / `rtl8721d_hal_init`
- 发包与睡眠：`wext_send_mgnt` / `rtw_send_mgnt` / `rtl8721d_wlan_suspend` / `ips_enter` / `ips_leave` / `SOCPS_SleepCG` / `freertos_pre_sleep_processing` / `vPortSuppressTicksAndSleep` / `km4_clock_gate` / `km4_clock_on`

---

## 6. 待验证 / 后续

- [x] BB(21) + RF(6地址/8条) 静态核实与板载 `rfCalVerify` 闭环校验（`pre-restore` 14 处被覆盖 → `post-restore` / `min-wake` 0 mismatch）
- [x] 修复 `wext_send_mgnt` `flags=0 → 2`，解决唤醒后偶发无发射尖峰
- [x] 定位并修复 `suspendSoftAP()` 后 `__wfe()` 穿透 + KM0 `sev`/`__wfi()` 错位门控导致的 ~4 分钟 `KM4_WDG` 死锁（无探针实测 >735s 零复位）
- [ ] **空口解调验证**：休眠唤醒后用另一台设备实测确认可正常收到 deauth 与关联/ping 通 SoftAP；或长期挂机（数小时+带客户端）观察稳定性
- [ ] 若后续升级 AmebaD SDK，重跑 `python scripts/extract_iqk_bb_regs.py` 核对寄存器清单是否变化
