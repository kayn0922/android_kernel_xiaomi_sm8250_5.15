# android_kernel_xiaomi_sm8250_5.15

小米 10 (umi) 的 **5.15 GKI 内核移植**,跑 LineageOS 23.2 (Android 16) 用户态。基线:android-gs-akita-5.15-android15 GKI 内核。许可证:**GPL-2.0**。

设备 DT 冻结使用官方 LOS boot 镜像的 dtb(md5 `b33831f8`)+ 自制 dtbo(v23),不重编 dtb;所有 DT 差异在内核侧兼容(带 `PORT-FIX` 注释)

## 当前状态(2026-08-14)

| 模块 | 状态 |
|---|---|
| 启动 | ✅ 内核 + init 全流程 |
| 显示 | ✅ msm_drm 完全初始化,cont_splash 接管屏幕 |
| SP (spss) | ✅ 固件复活:rproc attach + SSR 链全通,SP 发布 spss_addr |
| SP 应用层 | ⚠️ 指纹 HAL 的 SP 往返 SMC 卡死(SPU_READY 事件/qsee-irq 桥待查) |
| FBE / zygote | ⏳ FBE 已通(vendor fstab v2 重打包后 dm-41 挂载);zygote 未启动(见下) |

**当前卡点**:vendor 重打包(fstab `/data` → `fileencryption=aes-256-xts:aes-256-cts:v2`,配合 erase userdata)后 **userdata FBE 通过**(dm-41 挂载 ✓)、APEX 激活 ✓、晚期服务(health HAL 等)能起到 ~124s。**zygote 仍未启动**(bpf-progs-loaded 只执行了 `start netd`;还需让 init.rc 补丁里的 statsd/zygote start 生效);~112-120s 出现 SP/DSP 相关锁死(CPU5 RCU stall + CPU1 dspservice soft lockup)。屏幕停在 boot splash。

## 设备侧 system 需要 patch 的点

内核起来后,官方 LOS 用户态还需要这几处 system patch(TWRP 挂 /system 改):

1. **`/system/etc/init/hw/init.rc`** 三处:
   - `on early-init` 加 `setprop ro.crypto.type file` + `setprop ro.crypto.state encrypted`
   - `on bpf-progs-loaded` 加 `start statsd` / `start zygote` / `start zygote_secondary`(绕过 zygote-start 里 `wait_for_prop odsign.verification.done` 的阻塞)
   - 文件末尾加一个 PORTMARK 探针(确认 init.rc 解析到结尾,调试用)
2. **`/system/build.prop`** 追加 `ro.crypto.dm_default_key.options_format.version=2`(dm-default-key ABI:umi first_api_level=29 默认 legacy 4 段 table,5.15 GKI 内核要 6 段)
3. **`/system/etc/task_profiles/cgroups_{28,29,30}.json`** → `{"Cgroups": []}`(schedtune 等 4.19 私有 cgroup 在 5.15 不存在,缺失会导致服务崩)

vendor 侧还需重打包:`fstab.qcom` 的 /data 改 `fileencryption=aes-256-xts:aes-256-cts:v2`(原厂 `ice,wrappedkey` 的 v1+wrapped 被 5.15 上游 fscrypt 拒绝)。

**~~尽管现在不是很GKI吧~~**
