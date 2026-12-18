<div align="center">

# kpad-ipados-grid

**REDMI K Pad 2（HyperOS 4）原生桌面 iPadOS 化布局模块**

不换第三方桌面，完整保留 HyperOS 系统手势与最近任务，将原生桌面改造为 iPadOS 风格的 **横屏 6×5** 与 **竖屏 5×6**（纯图标居中收拢，支持 `pcols=4` 回退 `4×6`）网格。

![Version](https://img.shields.io/badge/version-v2.5.6-blue)
![Platform](https://img.shields.io/badge/HyperOS-4%20(Android%2016)-orange)
![Arch](https://img.shields.io/badge/arch-arm64--v8a-green)
![Root](https://img.shields.io/badge/Root-SukiSU%20%2F%20KernelSU%20%2B%20Zygisk-lightgrey)

</div>

---

## 📱 目标设备与适配环境

| 项目 | 实测规格 / 版本 |
|---|---|
| **目标机型** | **REDMI K Pad 2**（型号 `26048RP6AC`，代号 `yili`） |
| **屏幕参数** | 横屏 `3008 × 1880` / 竖屏 `1880 × 3008`，`403 ppi`（逻辑换算约 `1 dp ≈ 2.871 px`） |
| **系统版本** | `HyperOS 4.0.4.0.XAKCNXM.D02` · `Android 16`（SDK 36）· 内核 `6.12.69-android16` |
| **Root 与注入** | `SukiSU v3.0.0 (LKM)` + `NyaZygisk v2.5`（Zygisk Next API v4 + HyperOS Runtime API v1） |
| **适配桌面版本** | `com.miui.home` **`RELEASE-8.01.02.8604 / 9259`**、**`RELEASE-8.01.03.308 / 311`** 及后续升级版（自动扫描） |

---

## 🎨 已实现外观与 iPadOS 对照

通过接管原生桌面 `CellLayout._buildChildren` 与 `GridController._onActiveGridConfigChanged`，在保留 HyperOS 动画与系统手势的前提下，使横竖屏布局向 iPadOS / iPad mini 7 看齐：

### 1. 横屏外观对照（`3008 × 1880`，iPadOS 26 `6×5` 对齐）

| 视觉项 | HyperOS 原厂 (`6×4`) | 本模块已实现 (`6×5` iPadOS 26 对齐) | 观感与对齐效果 |
|---|---|---|---|
| **网格行列** | `6 列 × 4 行` | **`6 列 × 5 行`** | 从 4 行提升至 iPadOS 高密度 5 行排布 |
| **单元格宽** (`cellw`) | `125.04 dp` (`359 px`) | **`127.0 dp`** (`≈365 px`) | 对齐 iPadOS 26 居中收拢：图标水平净间距 `68.0 dp`（`≈195 px`，`1.15×` 图标宽） |
| **水平外边距** (`cellpad`) | `149.08 dp` (`428 px`) | **`143.27 dp`** (`≈411 px`) | 主网格居中收拢，外侧图标距屏边 `16.91%`（`≈508 px`，`cellpad 143.27 + (127-59)/2 = 177.27 dp`，对齐 iPad mini 7） |
| **单元格高** (`cellh`) | `125.04 dp` (`359 px`) | **`90.0 dp`** (`≈258 px`) | 紧凑纯图标 5 行行高，对齐 iPadOS 26 `6×5` 纵向节奏（Row 5 底 `73.9%`） |
| **图标尺寸** (`iconsize`) | `≈58.07 dp` (`≈167 px`) | **`60.0 dp`** (`≈172 px`) | 图标与文件夹缩略图大小统一；桌面普通图标由 `ShortcutConfigManager.initConfig` 快照驱动 |
| **图标顶部偏移** (`icontop`) | `33.48 dp`（文件夹固定偏低） | **`15.0 dp`** (`(cellh - iconsize)/2`) | 文件夹与普通图标严格水平居中平齐 |
| **首行顶部偏移** (`toppad`) | 原厂基线 | **原厂 `+17.0 dp`** | 对齐 iPadOS 26 纯图标首行距顶（约 `10.0%`）与底部呼吸空间 |
| **页面指示器间距** (`indspace` / `lindh` / `dotsize`) | 原厂默认 | **`2.0 dp` / `47.5 dp` / `16.0 dp`** | 圆点垂直中心对齐 `~81.0% H`，圆点尺寸与间距对齐 iPadOS 26；单页自动隐藏 |
| **Dock 图标 / 容器 / 圆角 / 底边距 / 图标间距 / 最近应用** | `≈58.07 dp` / 默认 / `10.2 dp` | **`60.5` / `95.5` / `12.0`（实得 `37.9 dp` 同心方圆角） / `6.5 dp` / `17.5 dp` (`0.58`) / `dockrecent=3`** | 独立解耦 `dockbottom`，即使系统隐藏小白条仍保持 `22 px`（`1.17% H`）悬空；`dockradius=12.0` 叠加垂直留白实得 `37.9 dp`（Dock 高的 `39.6%`）同心方圆角对齐 iPadOS 26；图标间距 `0.29×` 图标宽 |
| **图标标签排版** | `14.0 dp` / 默认字重 | **`10.0 dp` / `w600 Semibold` (`MiSans`)** | 配合 [kpad-ios-fonts](https://github.com/HyperQuartz/kpad-ios-fonts) 呈经典苹方 Semibold / SF Pro Text 效果 |

### 2. 竖屏外观对照（`1880 × 3008`，对齐 iPadOS 26 纯图标 `5×6`）

| 视觉项 | HyperOS 原厂 (`4×6`) | 本模块已实现 (`5×6` 对齐 iPadOS 26，可设 `pcols=4` 回退 `4×6`) | 说明 |
|---|---|---|---|
| **网格行列** | `4 列 × 6 行` | **`5 列 × 6 行`**（`pcols=4` 可切 `4×6`） | 30 格与横屏 `6×5` 容量 1:1 对称 |
| **单元格宽** (`pcellw`) | `125.04 dp` (`359 px`) | **`95.5 dp`**（`4×6` 为 `138.0 dp`） | 5 列居中收拢，左右留白宽于 Dock |
| **水平外边距** (`pcellpad`) | `≈77.7 dp` (`223 px`) | **`88.92 dp`**（`4×6` 为 `51.67 dp`） | 与 `pcellw` 精确居中（`2×pad + 5×w = 655.34 dp`） |
| **单元格高** (`pcellh`) | `125.04 dp` (`359 px`) | **`126.0 dp`**（`4×6` 为 `134.0 dp`） | 与 iPadOS 26 竖屏 5×6 行距比例一致 |
| **图标尺寸** (`piconsize`) | `≈58.07 dp` | **`60.0 dp`**（`4×6` 为 `59.5 dp`） | 与横屏图标及 iPadOS 26 竖屏 `9.13% W` 对齐 |
| **图标顶部偏移** (`picontop`) | 原厂默认 | **`33.0 dp`** (`(pcellh - piconsize)/2`) | 文件夹与图标垂直居中对齐 |
| **首行顶部偏移** (`ptoppad`) | `≈117.7 dp` (`338 px`) | **`86.0 dp`**（`4×6` 为 `60.0 dp`） | 还原 iPadOS 26 竖屏顶部呼吸留白 |
| **页面指示器区高** (`pindh`) | `86.29 dp` | **`144.0 dp`** | 平衡第 6 行与 Dock 之间的间距（圆点中心位于 `~85.3% H`，对齐 iPadOS 26） |
| **Dock** (`pdockicon` / `pdockh` / `pdockhmargin` / `pdockminh` / `pdockgap` / `pdockbottom` / `pdockrecent`) | 13 图标被压扁至 `52.8 dp` | **`58.0` / `78.0` / `15.0` / `72.0 dp` / `0.48` / `4.5 dp` / `pdockrecent=3`** | 对齐 iPadOS 26 竖屏满宽 Dock；多图标时容器不低于 `72 dp`；最近应用支持 `0` 隐藏 |

---

## ✨ 其他核心已实现功能

- **原生桌面无损注入**：基于 Zygisk Next API v4 + HyperOS Runtime API v1，在 `hyos_spawner` 的 `onAppSpecialized` 阶段命中 `com.miui.home`（Flutter AOT `libapp.so`），完整保留原厂流畅度、手势与最近任务。
- **横竖屏独立布局记忆（iPadOS 风格）**：旁路数据库独立保存横屏 `6×5` 与竖屏 `5×6`（或 `4×6`）的主屏页面与图标/小组件坐标（Dock 与文件夹内部共享），切换列数或首次转竖屏时自动重排，新装/卸载应用自动补位与清理。
- **防重叠与旋转写库保护**：
  - `PadRowColHandler` / `PhoneRowColHandler` 静态补丁将横屏模型原生识别为 `6×5`。
  - `GridOccupancyController.onOrientationChanged` 补丁默认禁用 `6×5 ↔ 4×6` 写库重排，防止横竖屏切换后图标重叠或被 4 列逻辑写坏数据库。
  - **v1.4.0 根治旋转状态标记**：通过 Dart `GridController.getDbDataOrientationPreKey` / `saveDbDataOrientationValue`（及 XML 兜底）原子同步 `is_vertical_data_in_db_on_*_mode`，并在冷启动时自动检测与自愈跨列损坏行。
- **免维护桌面升级适配（v1.4.0）**：内置 ARM64 指令/Stub 自动扫描器（`dart_scanner`）+ 磁盘 VA 缓存（`kpad_va_cache.bin`），在桌面版本升级后自动定位 `libapp.so` 与 `libapp_launcher.so` 偏移；并在冷启动阶段静态解析 `FontWeight` 与 `MiSans` 对象池偏移，统一改写全部 13 处桌面/文件夹/小组件标签 `TextStyle`。
- **文件夹视图一致性**：协同加载 `libHyperCeilerNative.so` 引擎，确保打开或渲染文件夹时图标尺寸与桌面保持一致。
- **抽屉模式箭头隐藏与 iPadOS 页面圆点对齐（v1.6.0）**：静态改写 `LauncherIndicatorState._getCurrentIndicatorType`，隐藏抽屉模式 Dock 上方的上箭头 `^`（仍完整保留桌面任意位置上滑呼出抽屉手势）；单页自动隐藏指示器，多页显示居中 `6.0 dp` 纯白圆点。
- **底部手势条解耦与桌面手势指示器隐藏（v1.6.3 / v2.5.6）**：挂钩 `GridController.screenMarginBottom` 将桌面 Dock 底边距与系统手势条高度解耦（默认横屏 `6.5 dp` / 竖屏 `5.5 dp`），即使隐藏手势指示器 Dock 仍保持悬空不下沉；v2.5.6 起在 `libhyper_os_aidl.dylib.so` 的 `LayoutParams::write_to_parcel` 仅针对桌面主屏窗口（`type == 1` 且标题含 `Launcher`）注入 `EXTRA_FLAG_HIDE_NAV_BAR_VISUAL`（`0x2000`），通过框架与 SystemUI 原生通路在桌面自动渐隐系统手势指示器，进入任意 App 自动恢复（`debug.kpad.hidegesture=0` 可关闭）。
- **Dock 图标间距对齐 iPadOS 与横屏主网格居中收拢（v1.6.6）**：`install_dockgap_patches` 在 Dart AOT 内联的 Dock 单格宽度计算处（`itemWidth = iconSize + iconSize × paddingRatio / 2`，`8604` 版 20 处 / `308·311` 版 16 处，共享同一 `paddingRatio ≈ 0.3517` 池常量）将该池加载替换为对应间距常量（v2.5.1 默认横屏 `0.60` / 竖屏 `0.56`），横屏图标净间距为 `17.7 dp`（`0.30×` 图标宽，对齐 iPadOS `0.286×–0.299×`）；同时横屏默认 `cellw 127.0`、`cellpad 143.27`，主网格外侧图标边距 `16.91%`（iPad mini 居中收拢风），`dockedge` 默认回退为 `0`。
- **Dock 同心胶囊圆角对齐 iPadOS 26（v1.7.0 / v2.5.1）**：iPadOS 26 主屏 Dock 遵循 `ConcentricRectangle` 同心圆角（`≈35%–42%` Dock 高），HyperOS 内部按 `dockRadius = (dockHeight - iconSize)/2 + scale × baseIconRadius` 渲染；默认 `dockradius=12.0 dp`（实得 `37.9 dp`，Dock 高的 `39.6%`），单条 `fmov` 即可精确完成（零 trampoline 开销；若设为 `20.0+ dp` 则钳位至 `50%` 纯半圆）。
- **运行时属性热调**：所有核心参数支持通过 `setprop debug.kpad.*` 实时覆盖调试，或随时一键关闭回退原厂。

---

## 📦 安装使用

前往 [Releases (v2.5.6)](https://github.com/HyperQuartz/kpad-ipados-grid/releases/tag/v2.5.6) 下载 `kpad-ipados-grid-v2.5.6.zip` 与 `install.sh`：

- **方式一：电脑端一键刷入**（需连接 `adb` 且已授权 Root）
  ```bash
  bash install.sh
  ```
- **方式二：手机端直接刷入**
  在 SukiSU / KernelSU 管理器中直接安装 `kpad-ipados-grid-v2.5.6.zip` 并重启，或命令行执行：
  ```sh
  /data/adb/ksud module install /sdcard/Download/kpad-ipados-grid-v2.5.6.zip
  reboot
  ```

---

## ⚙️ 调试开关（`debug.kpad.*`）

| 属性 | 说明 |
|---|---|
| `debug.kpad.padgrid=0` | 关闭全部网格改写（回退原厂布局） |
| `debug.kpad.cellw` / `cellpad` / `cellh` / `rows` / `iconsize` / `icontop` | 覆盖横屏对应参数（dp） |
| `debug.kpad.iconsnap=0` | 关闭图标尺寸快照 splice（桌面普通图标回到原厂尺寸，文件夹/Dock 仍生效） |
| `debug.kpad.snaplive=0` | 快照生效但不改写 live `IconConfig`（图标解码按原厂尺寸，略软） |
| `debug.kpad.pcols` | 竖屏列数（默认 `5`，可设为 `4` 回退 `4×6` 布局） |
| `debug.kpad.pcellw` / `pcellpad` / `pcellh` / `piconsize` / `picontop` / `ptoppad` / `pindh` | 覆盖竖屏对应参数（dp） |
| `debug.kpad.pdockh` / `pdockhmargin` / `pdockminh` | 竖屏 Dock 高度 / 水平总边距 / 多图标最小高度（默认 `78` / `15` / `72 dp`，`-1` 禁用） |
| `debug.kpad.cellshift` | 横屏首行顶部增量（默认 `17.0 dp`；`0` 关闭） |
| `debug.kpad.indspace` / `lindh` / `dotsize` | 页面指示器顶部偏移（`2.0 dp`）、横屏指示器区高（`47.5 dp`，圆点中心上移至 `~81.0% H`）、圆点逻辑尺寸（`16.0 dp`，对齐 iPadOS 26，`-1` 禁用） |
| `debug.kpad.hidearrow` | 隐藏抽屉模式上箭头（默认 `1`，`0` 恢复原厂箭头） |
| `debug.kpad.hidegesture` | 仅在主屏幕桌面隐藏系统手势指示器（默认 `1`，`0` 恢复显示；App 内始终保留） |
| `debug.kpad.dockicon` / `dockh` / `dockradius` / `dockbottom` | 横屏 Dock 图标（`60.5 dp`）、容器高（`95.5 dp`）、基准圆角（默认 `12.0 dp`，实得 `37.9 dp` 同心方圆角；设 `20.0+` 可钳位至 `50%` 纯半圆；`-1` 不改）、解耦底边距（`6.5 dp`） |
| `debug.kpad.dockgap` / `pdockgap` | Dock 内图标间距比例（横屏默认 `0.58`，净间距 `17.5 dp = 0.29×` 图标宽，对齐 iPadOS `0.289×`；竖屏默认 `0.48`；`-1` 恢复原厂 `0.3517` 即 `10.2 dp`） |
| `debug.kpad.dockedge` | Dock 胶囊水平内边距加倍（默认 `0` 关闭；设 `1` 时 `edgeSpacing` 不再除以 2，v1.6.5 的默认行为） |
| `debug.kpad.pdockicon` / `pdockbottom` | 竖屏 Dock 图标尺寸（`58.0 dp`）与解耦底边距（`4.5 dp`） |
| `debug.kpad.dockrecent` / `pdockrecent` | 横竖屏 Dock 最近应用最大数（默认均为 `3`；支持 `0` 隐藏，`-1` 禁用改写） |
| `debug.kpad.labelsize` / `labelwt` | 标签字号（默认 `10.0 dp`）与字重（默认 `600`） |
| `debug.kpad.rotreflow=1` | 恢复原厂旋转写库重排（默认禁用） |
| `debug.kpad.splitlayout=0` | 关闭横竖屏独立布局记忆（默认开启） |
| `debug.kpad.suite.en` / `persist.kpad.suite.en` / `debug.kpad.grid.en` | HyperQuartz 全家桶全局与单模块开关（`0` 跳过注入、`1` 开启，支持 `persist.*` 跨重启）；开机同步广播 `debug.kpad.suite.grid` 与 `debug.kpad.grid.{layout,dock_radius,dock_h,pdock_h,dock_bottom,pdock_bottom,hidegesture}` 供同系模块联动 |
| `debug.kpad.splitreset=1` | 重置横竖屏独立布局旁路快照 |
| `debug.kpad.crashlog=1` | 日志镜像输出到 crash buffer |

日志查看：`logcat -s KPAD_HYOS`

---

## 🧩 HyperQuartz 全家桶联动生态

本系列共 5 个原生模块专为 **REDMI K Pad 2（HyperOS 4 / Android 16）** 协同设计，互不冲突，可按需搭配使用：

| 模块 | 版本 | 负责范围与联动说明 |
|---|---|---|
| **[kpad-ipados-grid](https://github.com/HyperQuartz/kpad-ipados-grid)** | `v2.5.6` | **（当前仓库）** 横屏 `6×5` 居中收拢、竖屏 `5×6`、Dock 高度/间距/同心圆角、桌面手势指示器隐藏、抽屉箭头隐藏、页面指示器 `dotsize=16.0 / indspace=2.0 / lindh=47.5 / pindh=144.0`、标签 `10 dp / w600` |
| [kpad-ios-glass](https://github.com/HyperQuartz/kpad-ios-glass) | `v2.6.1` | iPadOS 26 Liquid Glass 原生着色器（锁屏/控制中心/通知中心 HWUI + 桌面 Dock/文件夹 HyOS Vulkan，与 `grid` 共注 `com.miui.home`） |
| [kpad-ios-fonts](https://github.com/HyperQuartz/kpad-ios-fonts) | `v2.4.1` | SF Pro Text VF + 苹方 SC 全 7 档字重（为 `grid` 桌面标签与 `statusbar` / 控制中心提供 `Semibold 600` 字体源） |
| [kpad-ios-statusbar](https://github.com/HyperQuartz/kpad-ios-statusbar) | `v2.5.1` | iOS 4 态圆角胶囊电池 + 状态栏/控制中心全套 SF Symbols + `Semibold 600` / `Medium 500` + 运行时 `30 dp` 状态栏侧边距 |
| [kpad-wallpaper-crop](https://github.com/HyperQuartz/kpad-wallpaper-crop) | `v2.1.0` | 竖屏 `1880×3008` 原生分辨率壁纸、横竖屏独立焦点/缩放与 `12 ms` 旋转零跳变（配合 `grid` 96 µs 布局热切） |

---

## 📂 目录结构与文档

```text
src/                 Zygisk / HYOS 注入与布局改写核心源码（hyos_probe.cpp 等，含完整中文注释）
module/              KernelSU / SukiSU 模块配置与开机挂载脚本（post-fs-data.sh）
tools/               编译、打包、一键安装、逆向定位与数据库修复脚本
docs/FINDINGS.md     完整的逆向过程、ELF/Dart/Rust 偏移推导与实测踩坑记录
baseline.md          原厂横竖屏像素与毫米级测量基线
```

- 深入逆向思路与踩坑总结请阅读：[docs/FINDINGS.md](docs/FINDINGS.md)
- 原厂布局测量基线请查看：[baseline.md](baseline.md)

---

## 🛠️ 从源码构建

需要 Android NDK（已测试 `30.0.16248370`）与 `build/hc/libHyperCeilerNative.v17ok.so`：

```bash
export ANDROID_NDK_HOME=/path/to/android-ndk
bash tools/build.sh      # 编译并 strip libkpad_hyos.so
bash tools/package.sh    # 生成 dist/kpad-ipados-grid-v2.5.4.zip
```

---

## ⚠️ 注意事项

1. **禁止在 `onLoad` / `preAppSpecialize` 中创建线程**：setcon 前多线程会触发 SELinux bounded transition 拒绝，导致 `system_server` SIGABRT / bootloop。
2. **禁止使用 `input` 模拟拖动桌面图标**：会导致 `com.miui.home` 原生 SIGSEGV。
3. **数据库备份与恢复**：实验前建议备份 `/data/user_de/0/com.miui.home/databases/launcher_rotatable6x4.db`。若因误开启旋转重排导致 4 列写坏数据库，可使用 [tools/kdb_install2.sh](tools/kdb_install2.sh) 与 [tools/pf_fix.sh](tools/pf_fix.sh) 恢复。

## License

本仓库自有代码供个人学习与研究使用。`libHyperCeilerNative.so` 来自 [HyperCeiler](https://github.com/ReChronoRain/HyperCeiler)（AGPL-3.0），分发需遵守其开源协议。
