# kpad-ipados-grid

Redmi K Pad 2（yili / HyperOS 4.0.4.0.XAKCNXM）桌面布局改造。目标：不换第三方桌面、保留 HyperOS 手势/最近任务，把原生桌面调成 iPadOS 风格的 6 列 × 5 行、图标/间距与首行位置。

## 现状（2026-11-27，v1.0.0）

- 注入链路：Zygisk Next API v4 + HyperOS Runtime API v1 → `hyos_spawner` 的 `onAppSpecialized` 命中 `com.miui.home`。
- 布局与排版全部由精简后的 `hyos_probe.cpp`（无实验死代码，编译支持 `8.01.02.8604/9259` 与 `8.01.03.308`）完成：
  - `CellLayout._buildChildren` 入口改写横屏 `6×5`（`cellw 135` / `cellpad 115` / `rows 5` / `cellh 98.5` / `iconsize 58.0` / `icontop 20.25` / `dockmargin 0` dp）与竖屏 `4×6`（对齐 iPad mini 7：`cellw 123.3` / `cellpad 81.07` / `cellh 129.5` / `iconsize 56.0` / `icontop 36.75` dp）。
  - `GridController._onActiveGridConfigChanged` 内部 splice：`toppad` 横屏 `+10.8 dp`、竖屏 `76.5 dp`。
  - `PadRowColHandler` / `PhoneRowColHandler` 静态补丁将横屏模型原生设为 `6×5`；`GridOccupancyController.onOrientationChanged` 补丁禁用 `6×5 ↔ 4×6` 写库重排以防止图标重叠与 4 列写坏数据库。
  - `padIndicatorSpacing` 静态 splice 为 `3.0 dp`；标签字号 `12.0 dp`、字重 `w600 Semibold`（`fontFamily=MiSans`）。
- **HyperCeiler 引擎必须保留加载**：`load_hyperceiler()` 负责文件夹视图按 icon 尺寸渲染。
- `tools/build.sh` 仅编译 `libkpad_hyos.so`（`-ffunction-sections -fdata-sections -Wl,--gc-sections` + `--strip-unneeded`，约 `227 KB`）。

## 目录

```
src/                 Zygisk/Neon 模块与 HYOS 探针源码
module/              Magisk/KernelSU 模块定义（module.prop、zn_modules.txt、post-fs-data.sh）
tools/               build.sh、package.sh、fileserve.py（8769）、logsink.py（8768）
dist/                已打包模块 zip
docs/FINDINGS.md     逆向与实测结论（权威）
build/               构建产物与设备侧脚本（gitignored）

third_party/HyperCeiler/   HyperCeiler 源码 clone（AGPL-3.0，gitignored）
build/hc/                  引擎 stripped .so（晚加载 fallback / 实验通道）
```

## 构建

需要 Android NDK（已测试 30.0.16248370）与 `build/hc/libHyperCeilerNative.v17ok.so`：

```bash
export ANDROID_NDK_HOME=/path/to/android-ndk
bash tools/build.sh      # 编译 zygisk + libkpad_hyos.so，并 strip debug 段
bash tools/package.sh    # 组装 dist/kpad-ipados-grid-v1.0.0.zip
```

产物：
- `build/lib/arm64-v8a/libkpad_hyos.so` — 主模块（无引擎内嵌；引擎由 `post-fs-data.sh` 放到 `/data/app/.../lib/arm64/` 供晚加载/实验）
- `build/zygisk/arm64-v8a.so` — 早期 Zygisk v5 探针（普通应用进程诊断用）

## 一键安装 / 设备侧部署

从 GitHub Release 下载 `kpad-ipados-grid-v1.0.0.zip` 与 `install.sh`，或克隆仓库后直接执行：

```bash
bash tools/install.sh
```

或在设备上用 SukiSU / KernelSU 管理器直接刷入 `kpad-ipados-grid-v1.0.0.zip` 并重启，也可通过命令行安装：

```sh
/data/adb/ksud module install /sdcard/Download/kpad-ipados-grid-v1.0.0.zip
reboot
```

读数：`logcat -s KPAD_HYOS`；`debug.kpad.probes=1` 时还会写 `/data/user_de/0/com.miui.home/kpad_hyos.log`。

## 常用调试开关

| 属性 | 作用 |
|---|---|
| `debug.kpad.padgrid=0` | 关闭全部网格改写（回原厂） |
| `debug.kpad.cellw` / `cellpad` / `cellh` / `rows` / `iconsize` / `icontop` | 覆盖横屏对应 dp 值 |
| `debug.kpad.pcellw` / `pcellpad` / `pcellh` / `piconsize` / `picontop` / `ptoppad` | 覆盖竖屏对应 dp 值 |
| `debug.kpad.cellshift` | 横屏首行顶部增量（dp，默认 10.8；0 关闭） |
| `debug.kpad.indspace` | 页面指示器上边距（dp，默认 3） |
| `debug.kpad.dockmargin` | Dock 底边距（dp，默认 0） |
| `debug.kpad.labelsize` / `labelwt` | 标签字号（默认 12.0 dp）与字重（默认 600） |
| `debug.kpad.rotreflow=1` | 恢复原厂旋转写库重排（默认禁用以防 6×5 重叠） |
| `debug.kpad.crashlog=1` | 日志镜像到 crash buffer |

## 警告

- **不要在 `onLoad` / `preAppSpecialize` 里创建线程**：setcon 前多线程会触发 SELinux bounded transition 拒绝 → system_server SIGABRT / bootloop。`onAppSpecialized` 后起线程是安全的。
- 不要用 `input` 注入拖动桌面图标：会让 `com.miui.home` 原生 SIGSEGV。
- 竖屏往返一次后 launcher 会把 `is_vertical_data_in_db_on_desktop_mode` 写成 true 并按 4 列重排 `favorites`；恢复脚本见 [tools/kdb_install2.sh](tools/kdb_install2.sh) + [tools/pf_fix.sh](tools/pf_fix.sh)（详见 FINDINGS §17）。
- 桌面布局实验前先备份 `/data/user_de/0/com.miui.home/databases/launcher_rotatable6x4.db`。

## License

本仓库自有代码为个人实验用途。`libHyperCeilerNative.so` 来自 HyperCeiler（AGPL-3.0），分发需遵守其许可。
