# Xiaomi Enuma / Elish 内核迁移顺序表

> 目标设备：Xiaomi Enuma（SM8250/Kona，4.19.157 基线）
>
> Elish（SM8250/Kona）作为共性层参考和对照目标；Elish 的启动结果不能替代 Enuma 的板级验证。

## 迁移原则

1. 先建立可重复的 GitHub Actions 云构建，再进行设备测试。
2. 先复用 SM8250/Kona 共性层，再分别合入 Elish/Enuma 板级差异。
3. 每一步都必须有可保存的日志和 artifact；失败就停在当前阶段，不跨阶段堆补丁。
4. 所有新镜像先做静态检查和临时启动设计；未经明确授权不刷写、不改 active slot、misc、retry、metadata 或 AVB 状态。
5. 旧 4.19 模块不能直接用于 5.15；所有 vendor modules 必须随目标内核重建并核对 vermagic、MODVERSIONS、Module.symvers、签名和依赖。

## 资源分层

### A. 可以优先复用的共性层

- `kona.dtsi` / `sm8250.dtsi` 及 SM8250/Kona SoC、GIC、RPMh、PMIC、QUPv3、USB、UFS、PCIe、音频 DSP、GPU/显示控制器、相机基础框架。
- Qualcomm Android vendor hooks、QMI/QRTR、remoteproc、GLINK/SMEM、共享电源与时钟驱动。
- Elish/Enuma 共同使用的 Qualcomm 固件加载和模块构建组织方式。
- Elish 已验证资源中的构建脚本、模块清单生成、日志采集和故障定位方法。

### B. 必须按机型分开审计的板级层

- `qcom,board-id`、`qcom,msm-id`、基础 DTB 与 DTBO overlay 选择。
- 显示面板、DSI 电源、背光、触控 SPI/I2C、触控 GPIO 和键盘/霍尔。
- 电池、电量计、充电泵、无线充和充电 GPIO。
- 相机传感器、摄像头板级配置与固件路径。
- WLAN/BT 电源、校准和固件变体。
- 指纹、音频 codec/功放数量与 GPIO。
- Enuma 5G/Modem/GNSS 相关节点；不得把 Elish 专属外置 GPS 节点直接复制到 Enuma。

## 阶段排表

| 阶段 | 工作内容 | GitHub 云构建/验证 | 通过门槛 | 失败处理 |
|---|---|---|---|---|
| 0 | 基线冻结 | 记录 4.19.157 Image/DTB/DTBO/module hashes、vermagic、设备 board-id | 证据可复现、Enuma/Elish 分离 | 只修审计，不改源码 |
| 1 | 源码与依赖审计 | 固定 publicwyext 5.15 commit；检查 Makefile、config、DTS/DTBO、build.config | Enuma/Elish 文件和 include/label/phandle 依赖有清单 | 不编译，补依赖 |
| 2 | 共性层静态闭环 | 对 Kona/SM8250 公共 DTS、Kconfig、驱动做预处理/引用审计 | 无未定义 include、label、Kconfig 选项；记录 Elish/Enuma 差异 | 只修共性层 |
| 3 | 配置闭环 | 分别从仓库现有 `kona_defconfig` 初始化，再合并 `sm8250-common.config` + 单一目标的 `elish.config` / `enuma.config`，执行 `olddefconfig` 并报告未识别/被改写选项 | `ARCH_QCOM`、`ARCH_KONA`、Xiaomi SM8250 与 overlay 构建链成立；机型关键选项与 DTS 目标分别核对，两个 `.config` 不互相污染 | 只修 fragment/merge 规则 |
| 4 | DTB/DTBO 编译 | 分别编译 Elish 与 Enuma DTB/DTBO；校验 board-id、compatible、overlay base | `dtc` 无 error；DTBO entry 与目标 board-id 对应；不混入另一机型节点 | 修 DTS/Makefile，不打包 boot |
| 5 | 纯内核编译 | 先编共性/最小目标，再分别编 Elish、Enuma | Image/Image.lz4、vmlinux、System.map、Module.symvers 生成；编译日志无 error | 修 API/Kconfig/驱动 |
| 6 | vendor modules 重建 | 生成全部目标模块、modules.dep/alias/load、签名和 vermagic 报告 | 不使用 4.19 `.ko`；模块与目标内核版本/KMI 一致 | 修模块/KMI，不启动 |
| 7 | 静态启动包审计 | 仅生成 boot/vendor_boot/dtbo 组合候选及 manifest；不自动刷写 | AVB/签名/大小/分区布局全部有明确状态；未验证项标红 | 不称可刷，不写设备 |
| 8 | 临时启动 | 先 Elish 对照，再 Enuma；仅使用可回滚的临时启动路径 | 设备能启动并拉取 pstore、dmesg、logcat、dumpsys；确认实际 board-id | 立即收集日志并回退，不改持久分区 |
| 9 | 子系统 bring-up | 显示→触控→USB/UFS→电池/充电→音频→WLAN/BT→相机→指纹→休眠 | 每项有 PASS/FAIL/证据，不以“能亮机”代替 | 回到对应 DTS/驱动阶段 |
| 10 | 持久化候选 | 只有用户明确授权后，评估签名/AVB/回滚策略 | 完整验证记录、回滚包和风险确认 | 默认不执行 |
| 11 | 7.3 评估 | 将闭环的 5.15 设备层迁移到 Android 18/7.3 Kleaf | 5.15 设备层稳定后再开始；建立 Enuma KMI 和 Kleaf target | 不从 4.19 直接跳 7.3 |

## 首轮云构建任务

当前个人 fork：

```text
https://github.com/kayn0922/android_kernel_xiaomi_sm8250_5.15
```

当前基线：

```text
branch: lineage-23.2
commit: 3c244a3c081a7e25cc65af4ec54532d1b6756755
Linux: 5.15.148
```

工作分支：

```text
enuma-port-plan-5.15
```

首轮 workflow 只做：

1. checkout 固定源码 commit；
2. 验证存在 `enuma.config`、`elish.config`、`sm8250-common.config`；
3. 检查 Enuma/Elish DTS/DTBO 入口和 Makefile 纳入关系；
4. 运行 `make ARCH=arm64 ... dtbs` 所需的静态/配置前置检查；
5. 生成审计报告 artifact；
6. 如果云环境工具完整，再分别尝试 DTB/DTBO 编译；
7. 不生成刷机 zip，不上传 boot.img，不自动执行 fastboot/ADB。

## 机型差异硬门槛

- Elish 的 `qcom,board-id = <0x2f 0>` 与 Enuma 的 `qcom,board-id = <0x2e 0>` 不得混用。
- Elish 的外置 GPS/特定显示和触控节点不得直接进入 Enuma overlay。
- Enuma 的 5G modem、充电、电池、相机和板级 GPIO 必须以 Enuma 原始 4.19 DTB/DTBO 与设备日志为依据。
- Elish 构建通过只证明共性层和 Elish 目标通过；Enuma 必须单独得到自己的 DTB/DTBO、Image、模块和运行日志。

## 当前状态

- 5.15 源码静态资源：存在 Enuma/Elish config 和 DTS/DTBO 材料。
- 候选 `.config` 起点已核实为 `arch/arm64/configs/vendor/kona_defconfig`（Make 目标 `vendor/kona_defconfig`）；此前写成 `kona-gki_defconfig` 是路径误判。首轮云构建会分别从它起步，再合入公共 fragment 与一个且仅一个设备 fragment。
- 源码基线的 `arch/arm64/Kconfig.platforms` 已新增 `MACH_XIAOMI_ENUMA` / `MACH_XIAOMI_ELISH`，依赖 `MACH_XIAOMI_SM8250`；`sm8250-common.config` 启用 `MACH_XIAOMI`、`MACH_XIAOMI_SM8250` 与 DT overlay 开关，设备 fragment 各自选型。
- 已补齐 5.15 源码闭环：在 `arch/arm64/Kconfig.platforms` 定义 Enuma/Elish profile 选项；common fragment 启用 Xiaomi 与 SM8250、DT overlay gate；vendor qcom Makefile 禁止两个 board profile 同时被选中。
- DTS 构建入口核实：`arch/arm64/boot/dts/qcom/Makefile` 在 `CONFIG_ARCH_QCOM=y` 下登记 `kona-xiaomi-enuma.dtb` / `kona-xiaomi-elish.dtb`；vendor qcom Makefile 在 `CONFIG_MACH_XIAOMI=y`、`CONFIG_MACH_XIAOMI_SM8250=y`、`CONFIG_BUILD_ARM64_DT_OVERLAY=y` 且 `CONFIG_ARCH_KONA=y` 时登记两种 overlay，基础列表为 `kona.dtb`、`kona-v2.dtb`、`kona-v2.1.dtb`。
- 本地 Windows：无 make/clang/dtc/bazel；改用 GitHub Actions。
- 当前没有编译、刷写或修改设备分区。
