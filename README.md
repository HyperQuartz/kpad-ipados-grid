<div align="center">

# kpad-ipados-grid

**REDMI K Pad 2（HyperOS 4）原生桌面 iPadOS 化布局模块**

不换第三方桌面，完整保留 HyperOS 系统手势与最近任务，将原生桌面改造为 iPadOS 风格的 **横屏 6×5** 与 **竖屏 4×6** 网格。

![Version](https://img.shields.io/badge/version-v1.4.0-blue)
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

### 1. 横屏外观对照（`3008 × 1880`，iPadOS 6×5 风格）

| 视觉项 | HyperOS 原厂 (`6×4`) | 本模块已实现 (`6×5` iPadOS 风格) | 观感与对齐效果 |
|---|---|---|---|
| **网格行列** | `6 列 × 4 行` | **`6 列 × 5 行`** | 从 4 行提升至 iPadOS 高密度 5 行排布 |
| **单元格宽** (`cellw`) | `125.04 dp` (`359 px`) | **`135.0 dp`** (`≈388 px`) | 适度放宽单格占位，图标横向呼吸感更好 |
| **水平外边距** (`cellpad`) | `149.08 dp` (`428 px`) | **`119.27 dp`** (`≈342 px`) | 收窄两侧大留白并严格左右居中，扩大主网格区占比 |
| **单元格高** (`cellh`) | `125.04 dp` (`359 px`) | **`98.5 dp`** (`≈283 px`) | 紧凑行高，完整容纳 5 行图标而不裁切 |
| **图标尺寸** (`iconsize`) | `≈58.07 dp` (`≈167 px`) | **`60.7 dp`** (`174 px`) | 图标与文件夹缩略图大小统一；桌面普通图标由 `ShortcutConfigManager.initConfig` 快照驱动 |
| **图标顶部偏移** (`icontop`) | `33.48 dp`（文件夹固定偏低） | **`18.9 dp`** (`(cellh - iconsize)/2`) | 文件夹与普通图标严格水平居中平齐 |
| **首行顶部偏移** (`toppad`) | 原厂基线 | **原厂 `+10.8 dp`** | 下移首行，平衡顶部与底部视觉重心 |
| **页面指示器间距** (`indspace`) | 原厂默认 | **`3.0 dp`** | 贴近 Dock 与网格底部，减少空隙 |
| **Dock 图标尺寸** (`dockicon`) | `≈58.07 dp`（与桌面强绑定） | **`58.0 dp`**（`dockHeightPx` 同步为 `78.3 dp`） | 与桌面解耦，保留端帽余量并同步窗口/容器高度 |
| **图标标签排版** | `14.0 dp` / 默认字重 | **`12.0 dp` / `w600 Semibold` (`MiSans`)** | 配合 [kpad-ios-fonts](https://github.com/MakeHyperLikeIos/kpad-ios-fonts) 呈经典苹方 Semibold / SF Pro Text 效果 |

### 2. 竖屏外观对照（`1880 × 3008`，对齐 iPad mini 7 `4×6`）

| 视觉项 | HyperOS 原厂 (`4×6`) | 本模块已实现 (`4×6` 对齐 iPad mini 7) | 说明 |
|---|---|---|---|
| **网格行列** | `4 列 × 6 行` | **`4 列 × 6 行`** | 保持 4×6 结构，按真机 iPad mini 7 比例重算间距 |
| **单元格宽** (`pcellw`) | `125.04 dp` (`359 px`) | **`138.0 dp`** | 4 列铺满，左右留白约 13.9% |
| **水平外边距** (`pcellpad`) | `≈77.7 dp` (`223 px`) | **`51.67 dp`** | 与 `pcellw` 精确居中（`2×pad + 4×w = 655.34 dp`） |
| **单元格高** (`pcellh`) | `125.04 dp` (`359 px`) | **`134.0 dp`** | 近似方形单元格 |
| **图标尺寸** (`piconsize`) | `≈58.07 dp` | **`59.5 dp`** | 与横屏 `60.7 dp` 视觉一致 |
| **图标顶部偏移** (`picontop`) | 原厂默认 | **`37.25 dp`** (`(pcellh - piconsize)/2`) | 文件夹与图标垂直居中对齐 |
| **首行顶部偏移** (`ptoppad`) | `≈117.7 dp` (`338 px`) | **`60.0 dp`** | 减少竖屏顶部空白 |
| **页面指示器区高** (`pindh`) | `86.29 dp` | **`44.0 dp`** | 消除第 6 行与 Dock 之间的断层 |
| **Dock** (`pdockicon` / `pdockh` / `pdockhmargin` / `pdockminh`) | 13 图标被压扁至 `52.8 dp` | **`58.0` / `86.0` / `41.0` / `58.0 dp`** | 13 图标时容器不低于 `58 dp`，图标/胶囊比例≈iPad mini 1:1.45 |

---

## ✨ 其他核心已实现功能

- **原生桌面无损注入**：基于 Zygisk Next API v4 + HyperOS Runtime API v1，在 `hyos_spawner` 的 `onAppSpecialized` 阶段命中 `com.miui.home`（Flutter AOT `libapp.so`），完整保留原厂流畅度、手势与最近任务。
- **横竖屏独立布局记忆（iPadOS 风格）**：旁路数据库独立保存横屏 `6×5` 与竖屏 `4×6` 的主屏页面与图标/小组件坐标（Dock 与文件夹内部共享），首次转竖屏自动顺序拆页，新装/卸载应用自动补位与清理。
- **防重叠与旋转写库保护**：
  - `PadRowColHandler` / `PhoneRowColHandler` 静态补丁将横屏模型原生识别为 `6×5`。
  - `GridOccupancyController.onOrientationChanged` 补丁默认禁用 `6×5 ↔ 4×6` 写库重排，防止横竖屏切换后图标重叠或被 4 列逻辑写坏数据库。
  - **v1.4.0 根治旋转状态标记**：通过 Dart `GridController.getDbDataOrientationPreKey` / `saveDbDataOrientationValue`（及 XML 兜底）原子同步 `is_vertical_data_in_db_on_*_mode`，并在冷启动时自动检测与自愈跨列损坏行。
- **免维护桌面升级适配（v1.4.0）**：内置 ARM64 指令/Stub 自动扫描器（`dart_scanner`）+ 磁盘 VA 缓存（`kpad_va_cache.bin`），在桌面版本升级后自动定位 `libapp.so` 与 `libapp_launcher.so` 偏移；并在冷启动阶段静态解析 `FontWeight` 与 `MiSans` 对象池偏移，统一改写全部 13 处桌面/文件夹/小组件标签 `TextStyle`。
- **文件夹视图一致性**：协同加载 `libHyperCeilerNative.so` 引擎，确保打开或渲染文件夹时图标尺寸与桌面保持一致。
- **运行时属性热调**：所有核心参数支持通过 `setprop debug.kpad.*` 实时覆盖调试，或随时一键关闭回退原厂。

---

## 📦 安装使用

前往 [Releases (v1.4.0)](https://github.com/MakeHyperLikeIos/kpad-ipados-grid/releases/tag/v1.4.0) 下载 `kpad-ipados-grid-v1.4.0.zip` 与 `install.sh`：

- **方式一：电脑端一键刷入**（需连接 `adb` 且已授权 Root）
  ```bash
  bash install.sh
  ```
- **方式二：手机端直接刷入**
  在 SukiSU / KernelSU 管理器中直接安装 `kpad-ipados-grid-v1.4.0.zip` 并重启，或命令行执行：
  ```sh
  /data/adb/ksud module install /sdcard/Download/kpad-ipados-grid-v1.4.0.zip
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
| `debug.kpad.pcellw` / `pcellpad` / `pcellh` / `piconsize` / `picontop` / `ptoppad` / `pindh` | 覆盖竖屏对应参数（dp） |
| `debug.kpad.pdockh` / `pdockhmargin` / `pdockminh` | 竖屏 Dock 高度 / 水平总边距 / 多图标最小高度（默认 `86` / `41` / `58 dp`，`-1` 禁用） |
| `debug.kpad.cellshift` | 横屏首行顶部增量（默认 `10.8 dp`；`0` 关闭） |
| `debug.kpad.indspace` | 页面指示器上边距（默认 `3.0 dp`） |
| `debug.kpad.dockicon` / `pdockicon` | 横/竖屏 Dock 图标尺寸（默认 `58.0` / `58.0 dp`，`-1` 禁用解耦） |
| `debug.kpad.labelsize` / `labelwt` | 标签字号（默认 `12.0 dp`）与字重（默认 `600`） |
| `debug.kpad.rotreflow=1` | 恢复原厂旋转写库重排（默认禁用） |
| `debug.kpad.splitlayout=0` | 关闭横竖屏独立布局记忆（默认开启） |
| `debug.kpad.splitreset=1` | 重置横竖屏独立布局旁路快照 |
| `debug.kpad.crashlog=1` | 日志镜像输出到 crash buffer |

日志查看：`logcat -s KPAD_HYOS`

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
bash tools/package.sh    # 生成 dist/kpad-ipados-grid-v1.4.0.zip
```

---

## ⚠️ 注意事项

1. **禁止在 `onLoad` / `preAppSpecialize` 中创建线程**：setcon 前多线程会触发 SELinux bounded transition 拒绝，导致 `system_server` SIGABRT / bootloop。
2. **禁止使用 `input` 模拟拖动桌面图标**：会导致 `com.miui.home` 原生 SIGSEGV。
3. **数据库备份与恢复**：实验前建议备份 `/data/user_de/0/com.miui.home/databases/launcher_rotatable6x4.db`。若因误开启旋转重排导致 4 列写坏数据库，可使用 [tools/kdb_install2.sh](tools/kdb_install2.sh) 与 [tools/pf_fix.sh](tools/pf_fix.sh) 恢复。

## License

本仓库自有代码供个人学习与研究使用。`libHyperCeilerNative.so` 来自 [HyperCeiler](https://github.com/ReChronoRain/HyperCeiler)（AGPL-3.0），分发需遵守其开源协议。
