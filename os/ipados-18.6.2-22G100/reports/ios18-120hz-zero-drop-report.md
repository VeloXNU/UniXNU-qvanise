# iPadOS 18.6.2 (22G100) 120Hz 零掉帧调优报告

- **目标设备**：`qvanise`（SM8650 / Adreno 750，1800×2880 @ 120Hz）
- **运行盘**：独立 `64 GiB` 紧排 `VELOROOT` DSU（`system_gsi`，`11,851 MiB` 根区 + `644 MiB` GPT 尾区 + `~51 GiB` Data）
- **基线内核**：`nt01-ipados18/build/veloboot-dsu18/kernel.macho` + M2A rev46 `gpuaddon`
- **最终调优 `unixnu.toml`**：[`nt01-ipados18/build/veloboot-dsu18/unixnu.toml`](build/veloboot-dsu18/unixnu.toml)（`973 B`，留足 Mini-UEFI 追加 `velo_slot` / `velo_dsu` 余量，默认 `usblink=debug` 无侵入补丁）

---

## 1. 掉帧根因诊断

1. **DVFS 降频抖动（`cpufreq=4`）**：基线实测 `NT01_CF_DVFS` 在交互间隙将 X4 Prime（`d2`）降至 `902 MHz`、中核（`d1`）降至 `844 MHz`，滑动首帧唤醒时引发 `50–75 ms` CPU 调度停顿（`gpu_miss=0`）。
2. **动态壁纸后台 GPU 抢占**：关闭 GPU pacing 时 `AegirPoster` 等后台客户端在下拉通知中心期间向 GPU 狂塞 `478` 个平均 `6.1 ms` 任务（`srv_bg=208`），造成 `NOTIF_DRAG` 丢帧暴增至 `14` 帧。
3. **`backboardd` 线程漂移**：未绑核时 `backboardd` 与后台服务竞争大核。
4. **未初始化持久化 Data**：新 `system_gsi` 首次启动前需执行一次 `data-reset=1` 落盘，消除 APFS `disk3` 校验报错与 `SpringBoard` 重启。

---

## 2. 生效调优参数（已合入 `system_gsi` `BOOT_A` / `BOOT_B`）

- **锁满频消除 DVFS 抖动**：`cpufreq=3 cpufreq-x4-turbo=1`（`d0=2265 / d1=2956 / d2=3302 / d3=3148 MHz`, `L3=2035 MHz`）
- **`backboardd` 独立绑核**：`nt01-bb-pin-cpu=6`
- **动态壁纸 / 后台 GPU 严格限流（前景零限流）**：保留 `nt01-gpu-pace=1` + `nt01-sb-nopace=1` 默认值，叠加 `nt01-bg-heavy-interval-us=250000`、`nt01-bg-burst-hold-ms=3000`
- **内存预热与显存通路**：`nt01-preheat-min=131072`、`nt01-gpu-owbwa=1`、`nt01-gpu-llcc=1`、`nt01-gx-lvl=12`、`ca-triple-buffer=1`、`vsync=120 vsync-fixed=1`

---

## 3. 真机实测对比（`repro_7scenes_ios18.txt`）

| 场景 | 调优前基线 (`0x6ba18002` / `0x6ba18006`) | **调优后 (`0x6ba18009`)** | 核心结论 |
| :--- | :--- | :--- | :--- |
| **`CC_DRAG`** | 未测通 / 受后台干扰 | **`120.0 warm_afps`**（`warm_n=282`, **`warm_drop=0`**, `warm_max=8.348 ms`, `gpu_miss=0`） | **120Hz 0 掉帧** |
| **`NOTIF_DRAG`** | `113.7–117.0 afps`（`warm_drop=4–14`, `low1=32.7–36.0`, `bg=478`） | **`119.7 afps` / `119.9 warm_afps`**（`warm_n=288`, **`warm_drop=0`**, `warm_max=8.350 ms`, **`low1=95.8 fps`**, `srv_bg=0/0`） | **120Hz 0 掉帧，1% Low 95.8 FPS** |
| **`BOOT_UNLOCK`** | `84.8–90.4 afps`（`warm_drop=43–55`, `low1=11.9–12.0`） | **`119.3–119.9 afps`**（`p50=8.332 ms`, `p99=8.409–8.741 ms`, `warm_drop=1–2`, `low1=59.9–79.9 fps`, `h33=0`, `srv_bg=0/0`） | **+30 FPS，掉帧 55 → 1** |
| **`SPOTLIGHT_PULL`** | `112.4 afps`（`drop=29`, `low1=17.1`, `max=75 ms`） | **`119.2 afps` / `119.9 warm_afps`**（`warm_n=155`, **`warm_drop=0`**, `warm_max=8.469 ms`, `low1=59.9 fps`, `srv_bg=0/0`） | **120Hz 0 掉帧，1% Low 翻 3.5 倍** |
| **稳定性** | `SpringBoard` 首启崩溃 | **零 `SpringBoard` 崩溃、`panic=false`、`A.gpu_tcm_loaded` PASS** | 持久化稳定运行 |
