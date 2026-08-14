# android_kernel_xiaomi_sm8250_5.15

小米 10 (umi) 的 **5.15 GKI 内核移植**,跑 LineageOS 23.2 (Android 16) 用户态。

- 基线:android-gs-akita-5.15-android15 GKI 内核(b3806421821c)
- 目标设备:umi / SM8250 (kona),LOS 23.2 官方包(lineage-23.2 分支用户态)
- 许可证:**GPL-2.0**(内核代码,含用户态头文件的 syscall 例外)

## 当前状态(2026-08-14)

| 模块 | 状态 |
|---|---|
| 启动 | ✅ 内核 + init 全流程(~17s 到 userdata 阶段) |
| 显示 | ✅ msm_drm 完全初始化,cont_splash 接管屏幕(032fe61a19df) |
| SP (spss) | ✅ 固件复活:rproc attach + SSR 链全通,SP 发布 spss_addr(baa8a8c91d0a) |
| SP 应用层 | ⚠️ 指纹 HAL 的 SP 往返 SMC 卡死(SPU_READY 事件/qsee-irq 桥待查) |
| FBE / zygote | ⏳ 待 vendor 重打包(fstab v2 等);官方 vendor 下 userdata FBE 必失败 |

## 构建

```sh
# ⚠️ 必须带 ARCH=arm64(裸 make 会用宿主 x86 配置重写 .config,丢掉 195 个配置)
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- kona-gki_defconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) KCFLAGS+="-Wno-format"
# 产物:arch/arm64/boot/Image.gz
```

工具链:GCC 16.1(aarch64-linux-gnu-gcc)。.config 若损坏,唯一可靠恢复源是 Image.gz 的 IKCONFIG:

```sh
scripts/extract-ikconfig arch/arm64/boot/Image.gz > .config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
```

## 刷机(冻结 DT 模型)

**核心原则:DT 不可重编。** 设备使用官方 LOS boot 镜像里自带的 dtb(md5 `b33831f8`,4.19 编号体系)+ dtbo 分区里自制的 v23 overlay。自编 dtb 的 phandle 体系与 dtbo fixup 不兼容,会卡 fastboot。所有 DT 差异都在内核侧做兼容(PORT-FIX 注释)。

刷机材料(不进本仓库,在 `/home/publicwy_ext/port_flash/`):

| 文件 | 用途 |
|---|---|
| `backup_umi/` | 官方 boot/dtbo/recovery 备份(dtb 源!) |
| `boot_base_perm.img` | magiskboot repack 基底 —— **必须用它!** cmdline 含 `deferred_probe_timeout=5 androidboot.selinux=permissive`,缺失时 deferred probe 波永不触发,显示/USB 全静默 |
| `dtbo_v23.img` + `overlay_v23_phyfix.dts` + `make_kona_dtbo.py` | 当前 dtbo 及其重建配方 |
| `kona-xiaomi-umi.dts` | 运行时 DT 参考镜像(官方 dtb + v23 overlay 合并,带符号表) |

流程(设备端 ARM magiskboot,host x86 版 repack 会卡 ABL):

```sh
adb push magiskboot boot_base_perm.img Image.gz dtbo_v23.img /tmp/
adb shell 'cd /tmp && ./magiskboot unpack boot_base_perm.img && \
  md5sum dtb   # 必须 = b33831f8be58b3a62427d837fe2a18a1
  cp Image.gz kernel && ./magiskboot repack boot_base_perm.img && \
  dd if=new-boot.img of=/dev/block/bootdevice/by-name/boot bs=1M && \
  dd if=dtbo_v23.img of=/dev/block/bootdevice/by-name/dtbo bs=1M && sync'
```

日志:pmsg 经 TWRP `/sys/fs/pstore/pmsg-ramoops-0` 拉取;**warm reboot 保日志,长按电源硬关机丢 DDR**。TWRP 每次重启 /tmp 清空、system 挂载会在两次 adb 调用间掉,单条命令内完成 mount+操作。

## 移植约定

- 所有为冻结 4.19 DT 做的兼容改动带 **`PORT-FIX` / `PORT-FIX(日期)`** 注释
- 缺失的 DT 资源(regulator/IRQ/rproc-handle 等)一律「可选化 + 降级」,不让 probe 死
- 调试插桩带 `KDBG-` 前缀;SP 探针在 `drivers/soc/qcom/spss_utils.c`(early/late/t+10s + 0xffc00000 链式捕获)
- 详细案情见 [PORT_GUIDE.md](PORT_GUIDE.md)
