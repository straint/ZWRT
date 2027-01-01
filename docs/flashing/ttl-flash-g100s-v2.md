# ZTE ZXEN G100S V2.0（`G100S-XG` 政企 FTTR Wi-Fi 6 主网关）TTL 刷机教程

- **适用机型**：ZTE ZXEN G100S HW V2.0（机身标签 `G100S-XG`，`vid=101` / `0x65`）
- **Target Profile**：`zte_g100s-v2`
- **硬件规格**：`ZX279133`（`133s` SecBoot，双核 Cortex-A53，频率封顶 `<= 1.2 GHz`）、512 MiB DDR（含 32 MiB WOE 预留）、GigaDevice 256 MiB SPI-NAND（`128 KiB` PEB、`2048 B` 页、`128 B` OOB、`8-bit` on-die ECC）、10G XG-PON/GPON/10G-EPON（上行 `GN28L96` @ 硬件 `I2C0 0x51`）+ 下行 FTTR mini-OLT（`ZX279201` + `UX3326` @ `i2c-fttr-bob 0x60`）+ 1× 2.5G (`RTL8226B`/`RTL8221B-VB-CG` @ `MDIO0 PHY1`, `gpio1.0` 复位, `ZX279201` UNI57) + 3× 1G + USB + MediaTek MT7916 DBDC Wi-Fi 6
- **引导特点**：**开启 SecBoot 的 `nand-ubi` 方案**（`16 MiB kernel @ 0x01700000` + `216 MiB ubi @ 0x02700000`，裸 FIT `config-1`），**首次刷机须先通过内存版完成备份与正式包升级，最后在重启进入 U-Boot 时修改并保存 `bootcmd`**

---

## 一、所需固件文件

| 用途 | 文件名 |
| :--- | :--- |
| **1. 内存引导包**（放进 TFTP 目录） | `zwrt-zte-zx279133-zte_g100s-v2-initramfs.itb` |
| **2. 正式持久化包**（在内存版中刷入） | `zwrt-zte-zx279133-zte_g100s-v2-squashfs-sysupgrade.bin` |

> [!CAUTION]
> **严禁与 `G100S-17N3`（HW V3.0，`vid=14`，512 MiB NAND，Wi-Fi 7）混刷！**
> 1. 本机型 `G100S V2.0`（`vid=101`）为 **256 MiB SPI-NAND**，`kernel` 起点为 **`0x01700000`**（并非 `G100S-17N3` 的 `0x01c00000`）。
> 2. 前 `23 MiB`（`mtd0..mtd6`，含 `u-boot`、`u-boot-env`、`others`、`parameter tags`、`wlan`、`usercfg`、`dbus`）与闪存尾部 **`1 MiB` `bbt_reserved`（`@ 0x0ff00000`）** 均为只读保护区，严禁擦写！
> 3. 原厂 `kernel1` / `kernel2` / `framework` / `framework1` / `plugin_data` 已全部并入 `kernel` + `ubi`，**没有原厂双系统回退槽**；操作前务必先完成 `printenv`、`mtd list` 与只读分区备份。

---

## 二、硬件连接与网络准备

1. **TTL 串口接线**：`3.3V` USB-TTL（严禁接 `VCC`），仅接 `TX`/`RX`/`GND`，参数 **`115200 8N1`**，流控 `None`（控制台 `ttyAMA0`）。
2. **电脑静态 IP 与 TFTP**：网线直连电脑与光猫网口，电脑设为静态 IP `192.168.1.100/24`（网关 `192.168.1.1`），启动 TFTP 服务端并放行 UDP 69 端口。

---

## 三、TTL + TFTP 刷机步骤（先内存升级，后改 U-Boot 环境变量）

### 第 1 步：中断进入 U-Boot 并留档原厂环境（暂不修改 `env`）

通电连按回车中断进入 U-Boot 命令行后，先留档原厂环境与分区表（**此处切勿修改或执行 `saveenv`**；注意 `saveenv` 会擦写 `0x280000` 处的单份 Env）：

```text
printenv
mtd list
```

### 第 2 步：不改环境变量，先 TFTP 加载并启动内存版固件

*(此处临时设置仅对当次引导生效，**切勿执行 `saveenv`**；`setenv initrd_high 0x8f800000` 为必须项，可避免 ramdisk 与 512M 内存高端 NPU/WOE 保留区碰撞。若内存版异常，直接断电重启即可无损回到原厂系统。)*

```text
setenv ipaddr 192.168.1.1
setenv serverip 192.168.1.100
setenv initrd_high 0x8f800000
ping 192.168.1.100
tftpboot 0x88000000 zwrt-zte-zx279133-zte_g100s-v2-initramfs.itb
bootm 0x88000000#config-1
```

等待跑码进入内存版 ZWRT（默认管理地址 `http://192.168.1.1`，`root` 无密码），先执行 `cat /proc/mtd` 核对 10 个分区，并备份前 7 个只读原厂分区（`mtd0`..`mtd6`）及尾部 `mtd9`（`bbt_reserved`）至外部电脑。

### 第 3 步：在内存版中格式化 `ubi` 分区并刷入正式固件

确认 `cat /proc/mtd` 中 `kernel` 为 `mtd7`、`ubi` 为 `mtd8` 后，将 `squashfs-sysupgrade.bin` 传至 `/tmp/` 并执行（注意先卸载可能自动挂载的原厂 UBI 卷）：

```bash
ubidetach -m 8 2>/dev/null || true
ubiformat /dev/mtd8 -y
sysupgrade -n /tmp/zwrt-zte-zx279133-zte_g100s-v2-squashfs-sysupgrade.bin
```

### 第 4 步：升级重启时中断进入 U-Boot，修改并保存 `bootcmd`

`sysupgrade` 刷写完成后会自动触发重启；**在重启瞬间立即连按回车 / 空格 / `Ctrl+C` 打断进入 U-Boot**（否则原厂 `bootcmd=zxboot` 仅认 `0x99999999` 签名头，无法直接引导裸 FIT），设置并保存以下已实机验证的永久启动命令：

```text
setenv bootcmd 'mtd list; mtd read spi-nand0 0x88000000 0x1700000 0x1000000; bootm 0x88000000#config-1'
saveenv
reset
```

执行 `reset` 后即由新 `bootcmd` 冷启动进入持久化 ZWRT 系统（`/overlay` 可用约 `172 MiB`）；后续升级直接在 LuCI 上传 `squashfs-sysupgrade.bin` 或执行不带 `-n` 的 `sysupgrade` 保留配置即可。若出现启动异常，可通过第 2 步 TTL + TFTP 启动 `initramfs.itb` 救砖。

---

## 四、DTS 分区布局与防变砖红线

| MTD | 分区名 | 起始偏移 | 大小 | 属性与说明 |
| :--- | :--- | :--- | :--- | :--- |
| `mtd0` | `u-boot` | `0x00000000` | `2.5 MiB` | **RO，严禁擦除**（`133s` SPL/U-Boot `V2.0.0P1N3`） |
| `mtd1` | `u-boot-env` | `0x00280000` | `512 KiB` | **RO，严禁在 Linux 侧随意擦除**（U-Boot Env `@ 0x280000`，仅通过 U-Boot `saveenv` 维护） |
| `mtd2` | `others` | `0x00300000` | `2 MiB` | **RO，严禁擦除** |
| `mtd3` | `parameter tags` | `0x00500000` | `2 MiB` | **RO，严禁擦除**（含 `bob_GN28L96_{gpon,epon}.bin`、`bob_ux3326.bin` 与出厂 `paramtag`） |
| `mtd4` | `wlan` | `0x00700000` | `2 MiB` | **RO，严禁擦除**（JFFS2，含 MT7916 `0x7916` `/caldata` 校准） |
| `mtd5` | `usercfg` | `0x00900000` | `8 MiB` | **RO，严禁擦除** |
| `mtd6` | `dbus` | `0x01100000` | `6 MiB` | **RO，严禁擦除** |
| `mtd7` | `kernel` | `0x01700000` | `16 MiB` | 可写，原厂 `kernel1` 起点（裸 FIT `config-1`） |
| `mtd8` | `ubi` | `0x02700000` | `216 MiB` | 可写，动态 `linux,ubi`（`ubi0:rootfs` + `ubi0:rootfs_data`） |
| `mtd9` | `bbt_reserved` | `0x0ff00000` | `1 MiB` | **RO，严禁擦除**（闪存尾部坏块表保留区） |
