# 实测与逆向结论

记录本项目中「已经验证过」的事实，避免重复踩坑。

## 1. 设备与 root

- 型号：REDMI K Pad 2（26048RP6AC，yili），3008×1880，403 ppi。
- ROM：HyperOS 4.0.4.0.XAKCNXM.D02（Android 16 / SDK 36）。
- Root：SukiSU v3.0.0（35000-6），LKM，内核 6.12.69-android16。
- Zygisk：NyaZygisk v2.5（内置，不是独立模块）。

## 2. 启动器进程模型

- `com.miui.home` **不是 zygote 直接 fork**：父进程是 `usap64`，`/proc/<pid>/exe` = `/system_ext/bin/hyos_spawner`。
- 因此标准 Zygisk API v5（zygisk/arm64-v8a.so）注入不到启动器；早期 v4–v7 探针在启动器 pid 上没有任何 `onLoad`。
- 正确方式：Zygisk Next API v4 + HyperOS Runtime API v1：
  - 模块里放 `zn_modules.txt`：`path=/system_ext/bin/hyos_spawner lib/arm64-v8a/libkpad_hyos.so`
  - `onModuleLoaded` 里 `getRuntime()` 判定 `ZN_RUNTIME_HYOS` 后 `registerModule`
  - `onAppSpecialized` 收到 `process_name/package_name/se_info`，`com.miui.home` 命中

## 3. bootloop 的根因

- 在 `onLoad` / `preAppSpecialize`（setcon 之前）创建线程 → 子进程 setcon 时 `security_bounded_transition` 拒绝 `zygote → system_server_startup`，system_server SIGABRT，zygote 循环重启。
- `onAppSpecialized`（uid/SELinux 已应用）里创建线程是安全的，v12 起验证通过。

## 4. 桌面布局数据

- 布局库：`/data/user_de/0/com.miui.home/databases/launcher_rotatable4x6.db`（SQLite，表 `favorites`/`screens`）。
- 存的是**一套 6 列横屏坐标**：
  - 大时钟小组件：cell(2,0)，span 2×2
  - y=2 行：AppShare(0)、笔记(1)、系统工具文件夹(2)、应用商店(3)、阅读(4)、酷安(5)
  - y=3 行：PiliPlus(0)、Kazumi(1)、抖音(2)、UU远程(3)、金铲铲(4)、英雄联盟(5)
  - Dock（container=-101）：设置…相机，cellX 2..7
- 竖屏 4×6 是这套坐标旋转得到的（库名 rotatable4x6）。
- 实验前务必备份 `.db` 和 `.db-journal`；设置 `debug.hyperceiler.layout.grid`（即使 enabled=0）会触发启动器重排并写盘。

## 5. 横屏实测基线（stock）

- 6 列，cell pitch ≈ 359 px，图标 cell 视图 347×359，图标本体约 167 px。
- 左右边距 434 / 434（各占 14.4% 屏宽）。
- 小组件 (1145–1863, 92–809)，图标两行从 y=809 开始。

## 6. HyperCeiler OS4 引擎

- 源码：`ReChronoRain/HyperCeiler` main 分支（AGPL-3.0），OS4 功能**未发布**。克隆在 `third_party/HyperCeiler/`（gitignored）。
- 手动构建（无 cmake/ninja 时）：源码在 `third_party/HyperCeiler/app/src/main/cpp`，中间产物在 `build/hc/`（未裁剪 so + xz .o）。
  - `clang++ --target=aarch64-linux-android33 -shared -fPIC -O2 -std=c++20 -fvisibility=hidden -DHYPERCEILER_DOCK_NATIVE_MOTION=1 -I. -Itargets/home/tweaks` + 全部 home/tweaks 源文件（xz 用 clang 以 C 模式单独编译成 .o），链接 `-landroid -lbinder_ndk -llog -static-libstdc++`。
  - `native_init` 正常导出。
- 引擎需要以 LSPosed native-hook 契约调用：`native_init({version=34, hook, unhook})`，hook 用 ZN `inlineHook/inlineUnhook` 包装，返回 0 表示成功。
- 加载位置：晚加载（libapp.so 之后）时：
  - `native_init` 返回非空，日志 `HyperCeiler.HomeLayout`、`DockNative` 正常；
  - `layout captures config=0 dock=0 heap=0 hits=0/0 bound=3 deltas=1 writes=0/0/0`；
  - workspace 边距 accessor `hits=0`，`WorkspaceSide ±100` 对 AppShare 位置零影响。
- 结论：现有 knob 依赖启动时计算的几何，晚加载拿不到；要改横屏列距必须在 `hyos_spawner` 子进程布局前加载（spawner 阶段注入，可用 memfd + android_dlopen_ext 规避 mount namespace 限制）。

### 6.1 引擎 native_init v34 原生支持 spawner 阶段（源码验证，未实测）

`third_party/HyperCeiler/app/src/main/cpp/targets/home/hyperceiler_home.cpp`（非 HYOS_BACKEND 构建，即我们的产物——两个 hook 安装日志字符串均在）：

- 进程身份：`is_hyos_spawner_process()`（父）与 `is_launcher_process()`（specialized 子，exe 仍为 hyos_spawner，靠 setprogname/身份缓存区分）。
- 在 **spawner 父进程**调 `native_init` 只做两件事（无线程创建）：
  - `install_property_hook()`：inline hook `__system_property_get`；
  - `install_process_name_hook()`：inline hook `setprogname`。
  两者都在 launcher 子进程 fork 前装好；inline hook 改代码段，随 fork 继承。
- 子进程的引擎激活信号（三重冗余，均在 specialize 后、libapp 静态初始化缓存几何前）：
  - `hooked_setprogname`：spawner fork 后调 `setprogname("com.miui.home")` → `start_home_layout_hooks("setprogname")` + `StartHomeLayoutEngine()` +（DOCK_NATIVE_MOTION）`start_dock_native_motion`；
  - `hooked_system_property_get`：主线程（`gettid()==getpid()`）首次属性读触发同一组启动（后台线程只透传标量覆盖，防 fork 污染）；
  - `on_library_loaded`（native_init 返回值）：源码注释明确是 "retry path for unusual linker ordering"——**无需我们驱动**。
- safe mode（`nativehook/safe_mode.cpp::decision()`）：属性读取 + 按 pid 缓存，无线程/文件 IO；unreadable 才 block（晚加载 rc 非空已证明属性可读）。
- pthread_create 只存在于 launcher-only 路径（home_layout_hooks worker、dock motion/health、haptic、gestures）——spawner 阶段调用无线程面，不触发第 3 节 bootloop 条件。

## 7. 模块安装与读数

- 模块 id：`kpad_ipados_grid`，安装到 `/data/adb/modules/kpad_ipados_grid/`。
- 打包：`bash tools/package.sh`（读 module.prop 的 versionCode 命名 dist zip）。
- 读数：`logcat -d -b crash -s KPAD_HYOS`；探针报告写在 `/data/user_de/0/com.miui.home/kpad_hyos.log`。
- 传输：PC `python tools/fileserve.py <zip>`（8769 推）、`python tools/logsink.py`（8768 收）；设备 `toybox nc <PC-IP> <port>`。
- SukiSU 不会 overlay 模块的 `system/` 目录；库通过 post-fs-data 复制到 `/data/app/*/com.miui.home-*/lib/arm64/`、`/data/local/tmp`、`/data/user_de/0/com.miui.home/`。

## 8. v0.18/v0.19：spawner 阶段嵌入加载（2026-11-20 实测，两次均卡开机，方案否决）

### 8.0 最终根因链（v0.19 实测后修正）

1. **`.incbin` 嵌入让 libkpad_hyos.so 从 1.4MB 涨到 3.6MB+，NyaZygisk 对这种大库的注入会静默失败**：v0.18/v0.19 两次启动探针**一行日志都没有到达任何落点**（kpad_hyos.log 停留在昨晚 23:42 v17 写的内容；crash buffer 无 KPAD_HYOS）——onModuleLoaded 从未执行，spawner 进程大概率在注入阶段就死/卡 → launcher 全灭 → 卡 splash。
   （v0.18 首启曾以为"晚加载日志正常"——那是误读：pid 18419 的日志是**昨晚 v17**的，不是 v0.18 的。）
2. **即使注入成功，spawner 阶段 dlopen 引擎也必死**：引擎 v17ok 二进制 `.init_array` 共 10 项，第 7 项（0x13bd3c）**无条件 `pthread_create`**（0x13c078）+ `pthread_detach`。fork 前多线程 → launcher 子进程 setcon 失败 SIGABRT——与昨晚 22:09 tombstone_16-20 的 `selinux_android_setcontext failed` 崩溃同构（那是更早探针版本在 zygote 里的同型事故）。
3. v0.18 换引擎（ad30f63f）与 v0.19 换回（54c7ae11）**都**卡——证明卡机与引擎版本无关，是"大库注入失败"主导。（昨晚 22:10 的 ad30f63f 前身引擎晚加载确实也崩过一轮——tombstone 22:09 时段——两个问题互相纠缠，v0.19 排除了引擎变量后剩下的就是大库问题。）
4. **结论：spawner 阶段（fork 前）加载引擎 = 死路**。嵌入/memfd/junction 全部绕不开 ①②。

### 8.1 v0.20 实测（成功稳定，early 两处卡点，待 v0.21 补路径）

- **系统稳定、桌面正常、探针全链路日志恢复**（ZN 小库注入正常再次反证 v0.18/19 是大库问题）。
- `onAppSpecialized` 里加载引擎的实测卡点：
  1. `opendir("/data/app")` → **errno=13（SELinux 拒 app 域列目录）**——两层扫描不可用；但 open/dlopen **绝对路径**不需要目录列举权（只需各级 traverse）。
  2. `dlopen("libHyperCeilerNative.so")` 相对名失败（"not found"）——libapp 未加载时 APK lib 目录还不在 linker namespace 搜索路径。
- 晚加载兜底成功（libapp 加载后相对名可解析），引擎已映射，行为=v17 基线。
- **实测 staged 引擎绝对路径**（更新/重装 com.miui.home 才会变）：
  `/data/app/~~<random>==/com.miui.home-<random>==/lib/arm64/libHyperCeilerNative.so`
- **v0.21 计划**：该路径作编译期默认值（属性 `debug.kpad.hc.engine_path` 可覆盖），onAppSpecialized 直接 dlopen 绝对路径。

- **时机**：`onAppSpecialized`（launcher 子进程、specialize 完成=setcon 已应用、libapp.so 尚未加载）：
  - 起线程安全（坑 1 结论，scan_thread 一直在验证）；
  - 引擎 hook 仍赶在 libapp 一次性几何计算之前；
  - `native_init` 的 `is_launcher_process()` 全路径直接激活，无需二次调用/setprogname 信号等待。
- **路径**：`find_staged_engine()` 两层扫描 `/data/app/~~RANDOM/com.miui.home-RANDOM/lib/arm64/libHyperCeilerNative.so`（post-fs-data staged；apk_data_file 是 app 域唯一 exec 允许位置，W^X 拒绝 /data/user_de）。找不到/失败 → scan_thread 晚加载兜底（现状）。
- **库尺寸回到 1.4MB**（无嵌入），ZN 注入安全性回到 v17 基线。
- 引擎锁定 `54c7ae11`（build/hc/libHyperCeilerNative.v17ok.so）。

- 引擎以 `.incbin` 嵌入 `libkpad_hyos.so`（`.rodata.hcengine`，符号 `kHcEngineStart/End`），`on_module_loaded`（registerModule 成功后）→ `load_engine_early()`：memfd_create → android_dlopen_ext(USE_LIBRARY_FD|FORCE_LOAD) → native_init({34, ZN inlineHook})。成功置 `g_engine_loaded_early=true`（fork 继承），scan_thread 跳过晚加载。实验开关 `debug.kpad.hc.second_init=1`（默认关）。
- **实测结果：launcher 崩溃循环 → 系统 soft reboot 卡 splash**。回退：强制重启 + 第一屏连按 3 次音量下（SukiSU 安全模式）成功恢复；模块已 `touch disable`。
- **崩溃根因（kpad_hyos.log 证据）**：晚加载路径日志 `hyperceiler dlopen ok → native_init rc=0x769d…` 与 v17 完全相同，但**引擎二进制换了**：
  - v17 引擎：md5 `54c7ae11…`（2,242,432 B，昨天验证 healthy）
  - v18 嵌入/staged：md5 `ad30f63f…`（build/hc 7.1MB 未 strip 版 `b4a5c5cf…` 的 --strip-debug 产物，2,837,872 B，**未经验证的另一次构建**）
  - 两次启动（首启 + soft reboot 后）均崩，launcher `failed to attach` 反复被 AMS 杀。
- **未解之谜**：early 阶段一行日志都没有（`early engine size=` 不存在），但设备上模块目录的 libkpad_hyos.so md5 已确认是 v18 新库（`77e34ece…`）。onModuleLoaded 跑了（`module loaded pid=2457 → registerModule rc=0` 在 launcher 继承的 g_report 里），load_engine_early 却像没执行。怀疑 ZN 对库的读取时机/来源（如开机早期先 mmap 了旧版、或有内部缓存）——待查。ZN 只在 launcher 崩溃链上扮演了"跑的是旧代码"的角色，这**不是**崩溃原因（晚加载才是崩点）。
- **tombstone 全部被清零**（读出全 \x00，MIUI 上报后清空），dmesg AVC 不可读（ksu 域），pstore 亦无——崩溃栈拿不到了，只能靠行为归因。
- **教训**：引擎二进制必须锁定 md5。v0.19 起构建脚本默认嵌入 `build/hc/libHyperCeilerNative.v17ok.so`（54c7ae11，从 v17 zip 解出归档），`HC_ENGINE_SRC` 可覆盖；构建日志打印引擎 md5。

### 8.2 事故时间线（2026-11-20 00:41–01:08，两轮卡开机）

1. 00:41 reboot → v0.18 首启 → launcher 反复 `failed to attach`（AMS 日志 pid 3911/3066…）→ 某个晚期实例（pid 18419）活着跑完 scan_thread 并写了 kpad_hyos.log → 系统 soft reboot。
2. 00:46 二次启动（post-fs-data 再次 staged ad30f63f 引擎，时间戳 00:46）→ 再次崩溃 → 卡 "Powered by Xiaomi HyperOS" splash，adb 离线。
3. 用户长按电源 + 第一屏连按 3 次音量下 → SukiSU 安全模式 → 系统正常、桌面恢复。
4. root 终端（MT，`su` 后 context=u:r:ksu:s0）执行 diag：确认模块文件 md5、禁用模块、拉回 kpad_hyos.log。

### 8.3 部署运维实测经验

- `ksud module install` 在设备重启时从 modules-update 迁移到 modules（重启后 modules-update 目录清空）；diag3 确认迁移后 md5 与 PC 一致。
- UI 自动化可替代设备侧手输：android_ui_type_text 保真（含空格；`&&` 建议分步执行避免歧义），长命令先截图验证再回车。
- fileserve/logsink 后台进程可能被系统清理，**每次使用前验证端口在听**（设备端 nc 超时 = Connection timed out 会写空文件，&& 链会断）。
- 安全模式后 MT 终端会话降权（提示符 `→`），需重新 `su`。
- android_logs（MCP）只拉 main buffer 且被系统日志淹没；KPAD_HYOS 在 crash buffer——root shell `logcat -d -b crash -s KPAD_HYOS` 才能看到，但软重启会清空。kpad_hyos.log（O_TRUNC 每启动重写）是唯一可靠落点。

## 9. com.miui.home APK 逆向（2026-11-20，base.apk 已存 build/apk/）

- 拉取：root shell `cat /data/app/~~<random>==/com.miui.home-<random>==/base.apk | toybox nc <pc> 8780`（tools/apkrecv.py 收，58,832,043 B）。
- `aapt2 dump resources` 全表仅 2084 行：**无 dimen 类型**；integer 仅 4 个（动画时长/文件夹计数）；无任何 grid/cell/workspace 几何资源。
- `res/xml/layout_hotseats_pad.xml`、`launcher_workspace_first_screen.xml` 等 = **默认图标摆放**（favorites 的 cell 坐标），非几何。
- `string/screen_cells_config_title`：网格**数量**有官方设置项（设置→桌面→屏幕格子，预设值），但精细几何（图标大小/列距/边距）不在其中。
- **判定：RRO/资源覆盖路线不可行**。网格几何完全在 native 层（libhyper_os_flutter.so + libapp.so，Rust/Dart 计算）——与 HyperCeiler 引擎必须 inline hook 的事实互证。
- 精细 iPadOS 化唯一可行路径仍是 **HyperCeiler 引擎 hook**（§8.1 的 onAppSpecialized 加载路线，v0.20+ 已验证 dlopen 路径打通）。

## 10. v0.24/v0.25：onAppSpecialized 加载成功，但 knob 打不到布局（2026-11-20 实测）

### 10.1 打通的部分（已验证，logcat KPAD_HYOS）

v0.24（skip_init 逃生阀在位 → 只 dlopen）与 v0.25（完整 native_init）均稳定，反复重启桌面不崩溃：

```
engine path hit: /data/app/~~<random>==/…/lib/arm64/libHyperCeilerNative.so
hyperceiler dlopen ok: <同一路径>
hyperceiler native_init rc=0x6d7f36aff8     ← 非空
engine load finished ok=1
engine already loaded; skipping late dlopen  ← 晚加载正确让位
```

- 部署要点（都已踩过）：`ksud module install` 只写 `modules_update/`，**必须真重启**才合并；MB 级库可直接 `nc` 覆盖 `/data/adb/modules/<id>/lib/.../libkpad_hyos.so` + `pkill -9 -f usap64` + 重新拉起桌面即可热换库（不必重启整机）。
- 日志坑：早期 `scan_thread` 用 `O_TRUNC` 重开日志文件会覆盖主线程刚写的行（表现为 dlopen/native_init 行"消失"）；v0.23 起改为单一 `O_APPEND` fd，问题消失。判断"引擎是否 early 加载"必须看 logcat 的 `KPAD_HYOS`（`logf` 会同时写 main buffer），不能只看 `kpad_hyos.log`（它靠 `flog("%s", g_report)` 在扫描阶段整体转储，时序上晚于 load）。

### 10.2 没打中的部分（关键结论）

引擎自身计数（`HyperCeiler.HomeLayout`）：

```
layout hooks live grid=0 cell=0x0 knobs=3/8 captures=0 animation=0/0
layout captures config=0 dock=0 heap=0 hits=0/0 bound=3 deltas=1 writes=0/0/0
layout hook hits …HotSeatLayoutDelegate.cellLayout=0 … d=-100   (其余全 0)
```

- **knob 值确实进入了引擎**（`deltas=1`，`WorkspaceSide` 的 -100 出现在 `HotSeatLayoutDelegate.cellLayout` 那一行）——但 `hits=0/0`：绑定的 hook **一次都没被调用**；`grid=0 cell=0x0 captures=0`：连网格尺寸都没捕获到。
- 即 v0.25 补上的 `on_library_loaded("libapp.so")` 也没能改变局面（引擎仍只 bind 3/8，且全部 hit=0）。
- **判读**：HyperCeiler 的 OS4 布局引擎所假设的 Dart/Flutter 布局入口，与本机这次 OS4.0.4.0 构建的实际代码路径不匹配（该功能上游标注 experimental、未发布）。early 加载时机已经不是瓶颈了。
- 同时注意 knob→hook 的映射在这份构建里看着也错位（WorkspaceSide 落到了 `HotSeatLayoutDelegate.cellLayout`）。

### 10.3 下一步的可选方向

1. **对着 libapp.so / libhyper_os_flutter.so 找真正的网格计算**：从已知常量（6 列、359px pitch、434px 边距）反查 AOT/Rust 代码，定位列距/边距的计算函数，再决定是改 HyperCeiler 引擎的目标表还是自己写 inline hook。
2. **组合官方设置**：设置→桌面→屏幕格子 改列数（官方预设），先把"列数"做到 iPad 观感，再叠加图标缩放（系统设置里的"图标大小"若有）——精度有限但零风险。
3. **换上游**：HyperCeiler 上游若有更新版 OS4 引擎（或社区 fork 适配 OS4.0.4），直接换引擎二进制重测（模块结构已就绪，只换 `system/lib64/libHyperCeilerNative.so`）。

## 11. 根因：NyaZygisk 的 inlineHook 在本机 HYOS 运行时上「装得上、不生效」（2026-11-20 对照实验）

### 11.1 逆向资产（已落盘）

- `libapp.so` 带 **`.gnu_debugdata`**（xz 压缩的迷你 ELF，含 **80,625 个 Dart 符号+地址**）。解出方法：读 `llvm-readelf -S` 拿该节 offset/size → `xz -dc` → `llvm-nm -S`。产物：`build/apk/syms_size.txt`。
- 引擎要的 10 个符号在**本机构建里全部存在**（`GridController.currentConfig` @0xb6dca4、`HotSeatsConstants2._dockGridConfig` @0x9e32dc、`GridSizeCalRules.correctWorkspaceCellSide` @0xa9ad98、`GridController.workspaceCellPaddingSide` @0x8e44fc 等）——即**名字解析不是问题**。
- 配置对象的字段是 double：`workspaceCellSideDefault` 读 `[x1+0x170]`、`screenMarginTop` 读 `[x1+0x270]`、`correctWorkspaceCellSide` 写回 `[x1+0x1f0]`。
- `libhyper_os_flutter.so`（18.9MB）与 `libresources_frb.so` 都不含布局代码（前者是 BoringSSL 等 C/C++，后者是 drawable 资源桥）。

### 11.2 对照实验（关键）

在自己的模块里装 8 槽通用 Dart 蹦床（Dart ABI：栈 x15、保留 x9–x11 与 flags；每槽独立计数），目标为 `GridCellDelegate.performLayout`、`Workspace.build`、`GridSizeCalRules.*` 等，另加一个 **libc `__system_property_get` 对照钩子**（必然高频调用）。

结果（`net_report` 自报，免 shell）：

```
mask=0xff            ← 8 个 hook 全部安装成功（返回 0）
w0=0x58000051        ← 目标首指令确实被写成 ZN 的 ldr x17,#8;br x17 蹦床
imgs=1 base=0x7486c57000 rx_anon_mb=0   ← 只有一份 ELF 映射，无匿名可执行拷贝
hits0..7=0,...       ← 全部 0（含 performLayout / Workspace.build）
ctl=0                ← __system_property_get 也是 0 次！
```

**结论：`ZN inlineHook` 返回成功、字节也确实被改写，但代码执行根本不经过补丁点。** 这不是"目标函数是死代码"（`__system_property_get` 不可能不调用），而是 hook 机制本身在本机 HYOS 运行时（NyaZygisk v2.5）上不生效——可能未刷新 icache，或补丁打在私有映射上而执行走另一路径。重新安装（unhook+hook）也无改善，`w0` 18 秒保持稳定。

### 11.3 这解释了整条问题链

HyperCeiler 引擎的 `captures=0 / hits=0/0 / bound=3` 与 `WorkspaceSide` 无效，根源就是它依赖 ZN 的 inlineHook，而该 hook 在本机不真正生效。knob 值能进入引擎（`deltas=1`）只是数据通路，钩子全部空转。

### 11.4 下一步方向

1. **自研补丁器**：`mprotect(PROT_READ|WRITE|EXEC)` → 改写目标首 16 字节为 `ldr x16,#8; br x16; .quad handler` → `__builtin___clear_cache`。我们的 8 槽蹦床与 Dart ABI 约定已就绪，只差替换安装方式。
2. 验证 `ctl` 在自研补丁下是否 >0（作为开关试验），再把同一机制用于 `GridSizeCalRules.*` / `performanceLayout` 定位真实布局路径。
3. 若自研补丁可用，则 HyperCeiler 引擎可通过"把 `hc_hook` 换成自研实现"复活——引擎的布局逻辑可能一次全部可用。

## 12. 自研 patch 器实验（2026-11-20，失败）与结论

### 12.1 做了什么

- 在 `libkpad_hyos.so` 实现 `self_hook()`：`mprotect(page, RW)` → 目标首 16 字节写 `ldr x16,#8; br x16; .quad handler` → `__builtin___clear_cache` → 恢复 RX；岛屿（含被搬走的 4 条指令 + 跳回 target+16）放在：
  1. 先尝试匿名 `mmap(PROT_READ|WRITE|EXEC)` —— **本机 app 域允许**（成功拿到 64KB，`island space: anonymous RWX at 0x6df9c5f080`）；
  2. 失败则退回到 libapp `.text` 尾部填充区（默认不可执行，需改 p_memsz，运行时不可用）。
- 8 个 Dart 目标全部 patch 成功：`self_hook <name> ok target=0x… island=0x…`，报告里 `mask=0xff`，回读首字 `w0=0x58000050`（正是我们的 `ldr x16,#8`）。
- 对照组同样 patch 成功（`__system_property_get`），并额外**按补丁地址直接调用一次**。

### 12.2 结果

```
mask=0xff  w0=0x58000050   ← 8 个 Dart 目标补丁字节就位且稳定
ctl=0                       ← 连直接调用都没有进入蹦床
hits0..7=0,…                ← 全零
```

即：**补丁字节确实写进了目标地址、且能稳定回读，但执行不经过它**。ZN 与自研两套实现表现一致，排除"某个 hook 库的 bug"，指向平台层机制（最可能是该 launcher 进程的代码页存在与补丁地址不同的实际执行映射/别名，或指令流在加载后被整体重定位到别处）。

### 12.3 结论：改用「静态文件 patch」（业界做法）

公开的 HyperOS 4 桌面改造项目（HyperOS-Rust-Launcher-Mod）明确写道：**所有改动都是对编译后 Dart/Rust 代码的二进制 patch，而不是运行时 hook**：

1. 在 `libapp.so` 里把可执行 LOAD 段**扩大**覆盖 `.text` 之后的零填充（他们的构建：代码岛 `0x1c46800`、数据页 `0x1c4c000`；本机构建 `.text` 结束于 `0x1c466d0`，其后到 `.dynamic`(`0x1c50000`) 之间是零填充）；
2. 把补丁点指令改成跳岛屿；岛屿只读数据页、用 x16/x17/v31，绝不调 Dart；
3. 数据页由 native helper 在运行期写（读 `Settings.System`）；
4. 通过模块挂载替换掉原 `libapp.so`。

我们已具备全部前置条件：**80,625 个 Dart 符号+地址**（`build/apk/syms_size.txt`）、几何函数定位（`GridSizeCalRules.*`、`GridController.*`、`corresponding performLayout`）、以及配置字段偏移（`0x170/0x1f0/0x270`）。

### 12.4 B 路线进展（2026-11-20）：离线 patch 工具已就绪

`tools/patch_libapp.py` 已实现并验证：

- 把 `libapp.so` 的可执行 PT_LOAD 从 `filesz/memsz=0x13b66d0` 扩展到 `0x13c0000`，覆盖 `.text`(结束 `0x1c466d0`) 到 `.dynamic`(`0x1c50000`) 之间的 39KB 零填充；
- 代码岛放在 `0x1c46800` 起（每槽 64B），数据页 `0x1c4c000`；
- 岛屿指令（已逐条核对）：`<原首指令 stp x29,x30,[sp,#-16]!>` → `ldr x16,#8` → `b +12`（跳过字面量）→ `.quad 数据页` → `ldr x17,[x16,#slot*8]` → `add x17,x17,#1` → `str x17,[x16,#slot*8]` → `b target+4`；
- 补丁点写入 `b island`（实测编码 `0x144d88c1`，落点正好 island）；
- **文件大小不变**（原位修改），因此可以直接在 `base.apk` 内（该条目是 STORED 未压缩）按字节替换。

本机 6 个候选点首指令均为标准 Dart 序言 `0xa9bf79fd`，可安全搬迁：
`GridController.workspaceCellPaddingSide`(0x8e44fc，返回 `[x1+0x70]`)、`GridSizeCalRules.correctWorkspaceCellSide`(0xa9ad98)、`workspaceCellSideDefault`(0xa9af18)、`GridController.hotSeatsHeight`(0x8f170c)、`HotseatLayerGetxController.horizontalPadding`(0xab816c)、`GridCellDelegate.performLayout`(0x15e6138)。

### 12.5 部署难点（待决策）

桌面是从 **APK 内**加载 `libapp.so`（`.../base.apk!/lib/arm64-v8a/libapp.so`），不是从 lib 目录。因此静态 patch 必须替换 `base.apk`：

- 条目是 STORED，大小不变 → 可原位覆盖字节；但 APK 签名必然失效。
- 公开模块的做法是**另装一个改包名的启动器**（`com.miui.home-mod`），而不是覆盖原 APK，正好规避签名校验。
- 待验证的折中：bind mount 覆盖原 `base.apk` 后，PackageManager 启动扫描是否因签名不符拒绝加载该包（若拒绝需回退方案：改包名重装 / 或用 mount 只覆盖 lib 目录并改 manifest 的 extractNativeLibs）。

### 12.6 A 路线的最终判定（2026-11-20，含交互触发）

在 v0.45 里把上报窗口拉到 60 秒，并在窗口内**手动左右切桌面页两次**（必然触发布局/动画路径），结果：

```
mask=0xff  w0=0x58000050    ← 6 个 Dart 目标补丁字节就位且稳定
copies=1                     ← 目标函数 16 字节指纹在全部可执行映射里只出现 1 次
hits0..7 = 0,0,0,0,0,0,0,0   ← 切页后仍然全零
ping=0/-999/0->0             ← 自测未执行（self_hook 对自己的库直接拒绝，见下）
```

判定：

- **补丁机制在 libapp.so 上是成功的**（字节写入 + 回读 + 稳定 + 唯一副本）。
- **这些 Dart 函数从未被调用**：连 `Workspace.build` / `CellLayout.build` 这种"渲染首页必须跑"的入口，在切页之后仍是 0。
- 因此 `hits=0` 不是 hook 失效，而是**目标选错了**——本机 OS4 桌面的主页网格不是由这些 Dart 类渲染的（这版是 Flutter+Rust 混合，首页很可能由 Rust/GetX 侧绘制），Dart 符号只是遗留/其他页面用。
- 对我们自己库函数的自测被 `self_hook` 拒绝（原因字符串已加入 `g_selfhook_reason`，但该库由 ZN 以非常规方式加载，`mprotect RW` 失败的可能性最大），所以"A 机制对本进程内任意代码都无效"这一最坏结论**并未被证实**。

A 路线若要继续，下一步应是**大范围扫描**：把候选表扩到 48+ 个（`syms_size.txt` 里 1328 个布局相关符号中采样），每个槽位独立计数，看是否存在任何一个会跳动——如果全都为 0，则可判定本机首页不由 Dart 绘制，需要转向 Rust 侧（`libhyper_os_*`）。

## 13. 同题开发者的结论（2026-11-20 检索）——网格权威在 Rust，不在 Dart

### 13.1 HyperCeiler issue #1711 + 作者 Gist（折叠屏 18 Fold，OS4 Rust 桌面）

<https://github.com/ReChronoRain/HyperCeiler/issues/1711> ·
分析文档 <https://gist.github.com/wowudila100/f661e78a2c3b9c0d062df1b07f1bc96f>

关键结论（与我们的实测完全吻合）：

- **网格权威值在 Rust 主程序 `libapp_launcher.so`**：`DeviceParam { cell_x, cell_y, cell_x_min, cell_y_min }` 是 4 个连续 i32，运行时用 RwLock 全局缓存；Dart 侧 HomeTweaks 全部报"写入成功"但**网格毫无变化**（我们也是 hits=0）。
- 他们的 Rust hook 从未绑定，日志 `layout rust image open failed ... exec_in_window=0`：**该 Rust 主程序的代码页不出现在 APK 条目窗口内**（疑为匿名页/合成命名），按"APK 文件窗口归属"的镜像发现必然失败。他们改用 `dl_iterate_phdr` 的尝试导致桌面 ANR + 重启后 KernelSU 关闭，已回滚。
- 他们给出的方向：① namespace 感知的镜像发现（`android_dlopen_ext`/native namespace API 取句柄与 bias），并用 getter 的运行时字节特征校验命中实际执行页；② 或 hook 设备规则层（`cal_grid_size` + 规则对象），还能天然区分内外屏。

### 13.2 我们在本机的验证：同一套 Rust 机制确实存在

在 `build/apk/libapp_launcher.so`（16.5MB）里：

```
DeviceParam { cell_x: {}, cell_y: {}, cell_x_min: {}, cell_y_min: {} }   @0x1e77e4（唯一）
cal_grid_size: x:{}, y:{}, layout_type:{}, ignore_cell_count:{}, reason:{}  @0x1e7b30（唯一）
src/.../grid_size_cal_rules.rs  @0x1c8042      src/.../phone_device_rules.rs @0x1efcfc
```

即：**我们之前把 Dart 的 `GridSizeCalRules/GridController` 当作布局入口是错层**——那些 Dart 符号在本机不被调用（§12.6 的 hits 全 0 由此得到解释），真正的 cell 行列/尺寸由 Rust `DeviceParam` + `cal_grid_size` 决定。

### 13.3 另一条相关情报：NyaZygisk 的 memfd 模块加载

<https://github.com/HSSkyBoy/NyaZygisk/pull/5>：ZN 现在由**根守护进程把模块 .so 包进 sealed memfd**，再用 `DlopenMem` 注入目标进程，以避免 confined 域（如 hyos_spawner）访问 `/data/adb/modules` 被 SELinux 拦。这解释了本机部分行为（模块库来自 memfd 而非模块路径；对自身库的 mprotect 自测被拒也可能与此相关）。

### 13.4 由此确定的新方向

1. **目标层改为 Rust `libapp_launcher.so`**，而不是 Dart `libapp.so`。
2. 镜像发现问题我们有现成武器：本模块里已有"在进程内扫描 `/proc/self/maps` 全部可执行映射 + 16 字节指纹匹配"的能力（§12 已实现并跑通），**正好可以绕开 #1711 卡住的"APK 窗口归属"思路**——直接按指纹在任意映射里搜索 `cal_grid_size`/getter 的实际执行页。
3. 找到执行页后，用已验证可用的 `self_hook`（对 libapp.so 已证明能写入）打补丁，或按设备规则层改 cell 尺寸/边距。

## 14. 交接摘要（2026-11-20 收尾，供下次会话直接接续）

### 14.1 设备与模块当前状态

- 设备：Redmi K Pad 2（yili），SukiSU + NyaZygisk，桌面正常。
- 已部署模块 `dist/kpad-grid-hyos-hc-v26.zip` 系列的**热替换库**（最新为 v0.45，`libkpad_hyos.so` md5 `ad0cb3d0…`，直接 nc 覆盖 `/data/adb/modules/kpad_ipados_grid/lib/arm64-v8a/`）。
- 该库行为：`onAppSpecialized` 加载 HyperCeiler 引擎（`native_init` 非空、晚加载让位）→ 用**自研 self_hook** 给 6 个 Dart 函数打计数补丁（无害：这些函数不被调用）→ 60 秒内 4 轮 `net_report` 上报 → 结束。
- `skip_init` 逃生阀已删除（引擎完整初始化）。设备验证稳定，无崩溃、无 bootloop。

### 14.2 已确证的事实（勿重复验证）

1. **Dart 层不是网格权威**：`GridCellDelegate.performLayout`、`Workspace.build`、`CellLayout.build`、`GridSizeCalRules.*`、`GridController.currentConfig` 全部 **hits=0**，切页交互后仍为 0。
2. **补丁写入机制有效**：`self_hook` 在 libapp.so 上返回成功、字节写入并可稳定回读（`w0=0x58000050`），且全进程只有一份代码副本（`copies=1`）。
3. **Rust `libapp_launcher.so` 才是网格权威**：`DeviceParam { cell_x, cell_y, cell_x_min, cell_y_min }` @0x1e77e4、`cal_grid_size: x:{}, y:{}, layout_type:{}, …` @0x1e7b30、`grid_size_cal_rules.rs` @0x1c8042、`phone_device_rules.rs` @0x1efcfc——与我们设备完全对应。
4. 上游 HyperCeiler 引擎**已内置 Rust 网格解析**（`app/src/main/cpp/targets/home/home_layout_elf_targets.h`，从 `.text` 里的字面量 + 结构分析推 `cal_grid_size`/`cell_count_x/y`/`resolve_dimen_px`），我们编译的引擎带这套逻辑。
5. 卡点与 issue #1711 一致：**Rust 主程序代码页无法按 APK 条目窗口归属**（`exec_in_window=0`），引擎因此绑定不上 Rust 目标。

### 14.3 下一步（按此顺序做）

1. **拿到 Rust 镜像的权威 base**：hook `android_dlopen_ext` / `dlopen`，当 `libapp_launcher.so` 被 Flutter 载入时捕获 handle，用 `dlinfo(handle, RTLD_DI_LINKMAP, &map)` 取 `l_addr`；在该 base 上用 `cal_grid_size` 附近 16 字节指纹校验命中的是实际执行页（这正是 #1711 建议的方向）。
2. 拿到 base 后**先尝试喂给引擎**：调用 `native_init` 返回的 `on_library_loaded("libapp_launcher.so", handle)`，看引擎是否打出 `layout rust targets X= Y=`；若绑定成功，cell 行列与 `resolve_dimen_px` 边距即可由引擎接管。
3. 若引擎仍不认，用我们自己的 `self_hook` 直接 patch `cal_grid_size` 或 X/Y getter（`self_hook` 已验证可写），把 cell 尺寸/边距改成目标值。
4. 横竖屏两套值：Rust 规则层能区分方向/设备类型，优先在规则层做。

### 14.4 工具与通道（都验证过）

- 构建：`bash tools/build.sh`（嵌入引擎）→ `bash tools/package.sh`（打包 zip）。
- 热部署（省重启）：PC `python tools/fileserve.py <so> <port>` → 设备 `toybox nc <PC-IP> <port> > /data/adb/modules/kpad_ipados_grid/lib/arm64-v8a/libkpad_hyos.so; pkill -9 -f usap64; am force-stop com.miui.home` → MCP `keyevent HOME`。
- `ksud module install` 只在**真重启**后合并；`force-stop` 不换库（spawner 常驻）。
- 读数：`net_report` 自报（PC `tools/logsink.py` 8768）+ `logcat -d -s KPAD_HYOS`；**`kpad_hyos.log` 自 11:00 起写入失败**（user_de 与 user/0 两条路径都打不开），不要依赖它。
- 逆向资产：`build/apk/libapp.so`（30MB）、`build/apk/libapp_launcher.so`（16.5MB）、`build/apk/debugdata.minielf` + `syms_size.txt`（80,625 个 Dart 符号）、`tools/patch_libapp.py`（离线静态 patch 工具，已能生成合法 ELF）。
- 若通过环境变量或 MCP 调 adb，请确保 `platform-tools` 在 PATH 中。

### 14.5 生态参考（再做之前先看）

- HyperCeiler #1711 + Gist：同题、同结论、同卡点（镜像发现）。
- HyperOS-Rust-Launcher-Mod：静态二进制 patch 路线（可改图标网格位置/图标尺寸）。
- HyperRefine：libxposed 102 + Rust NativeHook 封装，文档里有定位手段与 `NativeOnModuleLoaded` 用法。
- HyperChanger：LSPosed native patch，证明 OS4 桌面可注入 native hook。
- Facet #1：实证 Java/Xposed 模块进不去 hyos_spawner 派生进程，native 模块可以。
- NyaZygisk PR #5：ZN 用 sealed memfd 注入模块（解释本机若干现象）。

## 15. Rust/Dart 实测（2026-11-20 下午，v0.46–v0.55）

### 15.1 代码写入：mprotect RW→RX 在 APK 私有映射上被 execmod 拒绝

v0.47 用旧的 `mprotect(RW)` → 写 → `mprotect(RX)` 给 `libapp_launcher.so` 打入口补丁，四个补丁都"成功"，但 24ms 后启动器崩溃：

```
Fatal signal 11 SEGV_ACCERR fault addr 0x6e5ab66000  (Instruction Abort)
Cause: trying to execute non-executable memory.
#01 pc ... is_support_google_assist+96
```

崩溃页 = `base+0x6ed000`（正好是补丁页），说明 `mprotect` 恢复 RX 失败、页留在不可执行状态。原因是 `libapp_launcher.so` 是从 `base.apk` 的私有文件映射，恢复 `PROT_EXEC` 需要 SELinux `execmod`，app 域没有该权限。`libapp.so` 之前没崩只是因为被补的函数恰好不执行。

**可用写入路径：页克隆 + mremap（v0.49 起验证）**

1. 读取目标页 4KB，在缓冲里改好补丁；
2. `mmap` 一块匿名 RWX scratch，写入整页；
3. `mremap(scratch, 4K, 4K, MREMAP_MAYMOVE|MREMAP_FIXED, target_page)` 把匿名页搬到目标页地址。

匿名 VMA 不受 execmod 限制，PTE 交换时内容已就绪，不需要任何 `mprotect`。同页后续补丁直接 `memcpy`。实测 `libapp_launcher.so` 与 `libapp.so` 都可用，无崩溃。

`/proc/self/mem` pwrite 与 `process_vm_writev` 在本机对该映射返回 `EFAULT`，不可用（FOLL_FORCE 也写不进）。

### 15.2 Rust 钩子链路已完全打通（v0.50–v0.52）

- Rust 镜像发现：`dl_iterate_phdr` 命中 `libapp_launcher.so`（路径为 `base.apk!/lib/arm64-v8a/libapp_launcher.so`），`/proc/self/maps` 里没有该文件名（只有 base.apk），所以按文件名扫 maps 必然失败——这解释了 issue #1711 的镜像发现困境。
- 入口指纹：14 个函数的入口 16 字节全部与本机 2026-11-16 构建吻合（`fp=14/14`），`dlopen("libapp_launcher.so", RTLD_NOW|RTLD_NOLOAD)` 返回非空。
- 在 `onAppSpecialized` 里**同步**安装钩子（返回前完成），保证先于应用初始化。
- 补丁写入用页克隆，trampoline 放在匿名 RWX 岛；ADRP 用 `ldr xd,#8 / b +12 / .quad 页地址` 绝对化，岛与镜像相距 12GB 也能用。
- 8 个槽位全部绑定（`bound=0xff`），补丁字节稳定可读（`w0=0x58000050`）。

### 15.3 调用普查：Rust 网格路径在本机是死代码

启动后 60 秒内各钩子命中数（pid≈19000/21727，稳定复现）：

| 槽位 | 函数 | hits |
|---|---|---|
| 0 | DeviceConfigs::get_cell_count_x | 0 |
| 1 | DeviceConfigs::get_cell_count_y | 0 |
| 2 | get_cell_width | 0 |
| 3 | PhoneDeviceRules::get_grid_height_with_search_and_indicator | 0 |
| 4 | GridConfig::initialize 闭包 | 0 |
| 5 | resolve_dimen_px | 0 |
| 6 | **DeviceUtils::dp_to_px** | **16** |
| 7 | is_support_google_assist | 1 |
| 8 | parse_cells_size | 1 |
| 9 | LauncherCellCount::internal | 未绑定（该槽失败） |
| 10 | compute_cell_width_px_by_orientation | 0 |
| 11 | get_cell_width_for_provider | 0 |

即：**上游引擎定位的 GridConfig / cell_count / grid_height 全链路在本机从不执行**；Rust 侧只在做通用工具调用（dp_to_px）。`GridConfig` OnceLock 状态实测恒为 0（从未初始化），`DeviceConfigs` 的 cell 缓存为 6/4 且已初始化。

`DeviceConfigs` 的朝向 cell width 缓存（`base+0xf62f78` 竖屏对、`+0xf62f80` 横屏对）实测恒为 `0,0,0,0`，`apply_fold_cell_width_from_bundle` 从未写入——provider 不从这里取宽度。

### 15.4 Dart 层同样不执行（决定性对照）

v0.52/v0.53 用页克隆给 `libapp.so` 16 个 Dart 入口打补丁（全部 `mask=0xffff`、字节稳定），包含：

- OS4 的 `CellLayoutGetxController._cellToSize / _cellToPoint / _calCellXRange ...`
- `DeviceConfig.workspaceCellPaddingSide`、`GridConfig.workspaceCellSide`
- **每帧必跑的对照：`WidgetsBinding.drawFrame`、`BuildOwner.buildScope`**

启动后 60 秒内 **16 个槽位 hits 全 0**（多副本 `libapp.so` 也全部打了补丁）。只要 Flutter 在该进程渲染任何一帧，`drawFrame` 就必然命中——因此本机桌面**不是 Dart/Flutter 渲染的**，Dart 侧补丁对这个桌面没有意义。

### 15.5 桌面 UI 的真实层次（下一步方向）

- `com.miui.home` 的两个 APK（`/data/app/.../base.apk` 与 `/product/priv-app/MiuiHome/MiuiHome.apk`）**都没有 classes.dex**（zipfile 复核 939/935 条目，无任何 dex）。
- Manifest 只有 `<uses-library android:name="hyperos.rustruntime.v5" android:required="true">`；对应 `/system_ext/framework/hyperos.rustruntime.jar` 仅 **898 字节**、vdex 仅 **92 字节**，都是占位。
- `cellWidth` 字符串出现在 `/system/framework/framework.jar`、`/system/framework/services.jar`、`/system_ext/framework/miuix.jar`、`miui-framework.hyperviewscale.jar`。
- `miuix.jar`（9.4MB）里有 `Lmiuix/flexible/view/HyperCellLayout;` 与 `Lmiuix/flexible/grid/strategy/DynamicColumnFixedCellWidthGridStrategy;`——**"动态列 + 固定单元格宽度"网格策略**，与实测的"固定 359px 单元、按朝向改列数"完全吻合。
- uiautomator 能看到 `com.miui.home:id/workspace`、`icon_icon` 等原生 View，说明桌面由原生 UI 框架（Miuix/HyperOS runtime）构建，代码在 framework 侧（preload/boot classpath），不在 APK，也不在 Dart/Rust 应用层。

因此真正要改 359px 这个"固定单元格宽度"，入口应在 **HyperCellLayout / DynamicColumnFixedCellWidthGridStrategy 的配置来源**（或 framework 侧的桌面网格实现），而不是 GridConfig/Dart。

### 15.6 运维

- 页克隆/钩子安装日志关键字：`clone_page ok`、`dart census`、`rust hooks bound=`、`rust hit <idx> caller=...`。
- `KPADRDAT`（GridConfig/DeviceConfigs 状态）、`KPADCW`（朝向宽度缓存）、`KPADRUST`（Rust 命中）、`KPADRPT`（Dart 命中）四类自报都可用。
- `am start -a android.intent.action.MAIN -c android.intent.category.HOME` 可代替 HOME 键在终端里拉起桌面（MCP 的 HOME 在 MT 前台时偶尔无效）。

### 15.7 miuix.jar 反编译（JADX，2026-11-20 13:xx）

JADX 1.5.7（用 Android Studio 的 JBR 运行）。`miuix.jar`（9,390,577 B，md5 `6cd6bca6afa1e96fc026e6e0b19e5f11`）已拉到 `build/apk/miuix.jar`。

**已确认的类**

- `miuix.flexible.grid.HyperGridLayout`：`mCellWidth` 来自 `miuix:cell_width` 属性（`TypedArray.getDimension`，默认值 **1.0f**）；`mode=2` 时调用 `DynamicColumnFixedCellWidthGridStrategy.getConfiguration(paddingStart, mMinColumnSpacing, mMaxColumnSpacing, mCellWidth, mColumnMultiple)`；对外有 `setCellWidth(float)`。
- 策略数学：`columnCount=(可用宽+minColumnSpacing)/(minColumnSpacing+cellWidth)`，`cellWidth` 原样返回，`columnSpacing=min((可用宽-列数×cellWidth)/(列数-1), maxColumnSpacing)`。与实测"固定 359px、按朝向改列数"在数学上吻合。

**否定结论（重要）**

- 两个 MiuiHome APK 的全部 XML（90/86 个）里没有任何 `HyperGridLayout`/`cellWidth` 引用；
- `libapp_launcher.so`/`libapp.so` 里没有 `HyperGridLayout` 或 `DynamicColumnFixedCellWidth` 字符串；
- uiautomator 里 `com.miui.home:id/workspace` 的类名是 `android.view.View`（不是 HyperGridLayout）。

即：**首页工作区不是 Miuix HyperGridLayout**，miuix 的策略只是公式吻合。下一步应转向运行时调用栈（Frida/LSPlant hook `View.onMeasure/onLayout` + native backtrace）或进程内 native 库清单，确认真正的网格实现位置。

**副作用**：rcomp=411 实验（当时误把参数喂给了 `parse_cells_size`）触发的热座重排被 launcher 写进了布局 DB，重启后 Dock 仍是 8 图标布局（从 314px 起）。原始布局备份在设备 `/sdcard/Download/kpad_backup/`。

### 15.8 进程内库清单与 Dart 副本判定（v0.57–v0.59）

**库清单**（`KPADLIB`，pid 16923/20530）：进程内匹配 `hyper|launcher|miui|rust|flutter|libapp|render|widget|view|hwui|skia` 的唯一 .so 共 **173** 个，主要是 `/system_ext/lib64/libhyper_os_*.so` 模块化运行时；其中 UI 相关的关键库：

```
/system_ext/lib64/libhyper_os_ui_private.dylib.so   2,399,240 B
/system_ext/lib64/libhyper_os_ui_public.so            566,520 B
/system_ext/lib64/libhyper_os_foundation_private.dylib.so 134,320 B
/system_ext/lib64/libhyper_os_graphics_private.dylib.so   267,368 B
/system_ext/lib64/libhyper_os_resources_private.dylib.so
/system_ext/lib64/libhyper_os_flutter.so
```

`libhyper_os_ui_private` 的符号是窗口/场景层（`WindowController::{request_layout,measure_hierarchy,perform_traversals,relayout_window,...}`、`WindowRoot`、`DragManager`、`SceneTransitionManager`），grep `grid/cell` 只命中 `core::cell`，没有网格 widget。线程里有 **DartWorker(3)**、`rt-launcher-mai(4)`、`app-frb-pool(8)` 和 HyperCeiler 的 `hc-home-layout`。

**Dart 副本判定**（关键）：用两个函数的**唯一 16 字节窗口**扫描全部可执行映射（窗口取自函数体内 +0x10，先离线确认在 libapp.so 中唯一）：

- `WidgetsBinding.drawFrame+0x10`：**draw=1**，地址 `0x7a48ce89a4`（base.apk 映射）
- `SchedulerBinding.handleDrawFrame+0x10`：**handle=1**，地址 `0x7a48c4a980`（base.apk 映射）

即 **Dart AOT 代码只有一份、就在 libapp.so 里**。结合 v0.52–v0.55 给这 16 个入口（含 drawFrame）打补丁后 hits 全 0：**首页显示期间 Dart/Flutter 根本没有出帧**，桌面是原生 UI 渲染，Dart 部分只在其他 Flutter 场景（设置/最近任务等）才会跑。

**推论**：359px 网格在原生 UI 层（HyperOS Rust runtime / `engine_platform` / `libhyper_os_ui_private` 的场景与 measure 路径），需要运行时栈来定位具体组件；静态符号里没有现成的 grid 组件。下一步建议 Frida hook `View.onMeasure/onLayout` 或 `WindowController::measure_hierarchy`，dump 调用栈确认真正算网格的函数。

### 15.9 原生 UI 库与 Dart census 稳定性（2026-11-20 13:30–13:40）

**`libhyper_os_ui_private.dylib.so`（2,399,240 B，已拉到 `build/apk/`）**

- 有 4,698 个 dynsym，`.gnu_debugdata` 36KB；符号集中在窗口/场景层：`WindowController::{request_layout,measure_hierarchy,perform_traversals,relayout_window,...}`、`WindowRoot`、`DragManager`、`SceneTransitionManager`、`input_method` 等。
- 全库 grep `grid|cell|workspace` 只命中 Rust 的 `core::cell`，**没有网格 widget**；它是窗口/场景框架，不是桌面网格实现。

**`libnative_widget_sdk.so`（2,752,104 B，APK 内 `lib/arm64-v8a/`，已提取）**

- 是 **Flutter Rust Bridge** 库（`frbgen_native_widget_sdk_*`），导出 `AppWidgetHost`、`RemoteViews`、`LayoutParamAction`、`ViewGroupActionRemove`、`SetOnClickResponse` 等 API——Dart 通过它创建/摆放原生 View。桌面上的 `icon_icon` 等原生 View 很可能就是这条路创建的。

**Dart census 打开时启动器会死（重要）**

- v0.56 起 census 默认关闭，设备稳定（pid 25185，mask=0，跑满 10 轮）。
- 打开 `debug.kpad.dartcensus=1` 后：pid 23969 只报到 round 1（约 40s）就消失；pid 24309 只报到 round 0；**无交互也会死**。
- 说明 16 个 Dart 补丁里至少有一个函数在启动后 ~40s 内执行，且我们的 Dart trampoline 让进程崩溃（hits 在崩溃前可能已自增，但来不及上报）。
- 这条线索反过来证明 **Dart 代码在启动器里确实会执行**；之前的 hits=0 是因为很多入口不在启动窗口里跑，或目标选得不对。

**下一步（优先）**：对 16 个 Dart 钩子做二分（先装前 8 个、再装后 8 个），找出导致崩溃的那个函数；它就是启动器真正执行的 Dart 入口之一，修好 trampoline 后即可用它的调用上下文定位网格逻辑。


### 15.10 全局符号搜索 + 几何 census（v0.60，2026-11-20 13:40–13:46）

**搜索结论：网格在 Dart 的 Flutter Grid 体系里**

- `DeviceConfig.cellWidth` @0xa44948（**35 个直接 BL 调用点**，返回 double 在 d0）、`DeviceConfig.cellHeight` @0xa47b60（13 个）
- `GridConfig.cellWidth` @0x11451a0（2 个）、`GridConfig.cellHeight` @0xa97d08（3 个）、`GridConfig.iconSize` @0xa9720c
- `_FixedChildSizeGridDelegate.performLayout` @0x15e6704 / `shouldRelayout` @0x15d9d58（虚调用，0 个直接 BL）
- `SliverGridDelegateWithFixedCrossAxisCount.getLayout` @0x16ffb80（5 个）、`RenderSliverGrid.performLayout` @0xfa4038、`RenderGridLayout.performLayout` @0xfccd80
- `FlutterGridLayout.generateLayoutParams` @0x17e75e8；`NativeWidgetSdk` 类（FRB）与 `GridLayoutParameters`
- 以上入口 16 字节均为标准 Dart prologue `a9bf79fd...`（注意：Dart 段 file offset == vaddr，早前用 `va-0x4000` 读字节是错的）

**v0.60 几何 census（16 槽，替换旧 GetX 列表）**

- 槽 0/1 = `DeviceConfig.cellWidth/cellHeight`，stub 支持在原始返回后**覆写 d0**，由 `debug.kpad.cellw` / `debug.kpad.cellh` 控制（v0.60 已设 cellw=411 尝试）。
- 槽 2–13 = GridConfig/Delegate/Render/FlutterGridLayout/padding/iconSize/Workspace.build；槽 14/15 = drawFrame/buildScope 对照。
- 实测（pid 27097，mask=0xffff）：round 0 全 0；round 1 **drawFrame=1、buildScope=1**，其余几何槽全 0；随后进程在 round 2 前死亡。后续进程 27511 同样 round 1 后死亡。
- 结论：**Dart/Flutter 确实在出帧**（drawFrame 命中），但我们的 Dart trampoline 会在出帧后不久杀死启动器；崩溃者可能是 drawFrame/buildScope 本身，或某个几何 getter 在轮次间隙执行一次后崩溃（计数来不及上报）。`cellw=411` 的覆写未得到验证机会。

**下一步（按序）**

1. 只装槽 14/15（drawFrame/buildScope）做对照：若仍崩，说明自研 Dart trampoline 本身不安全（与具体函数无关）。
2. 若 trampoline 不安全，改用 ZN inlineHook（引擎已验证的 Dart hook 机制）或修正 trampoline（重点查 x15 使用、ADRP 展开、d0 覆写时序）。
3. trampoline 修好后，先用只含 `DeviceConfig.cellWidth` 的 1 槽 + `debug.kpad.cellw=411` 做最小验证，再看图标 pitch 是否从 359 变成 411。

### 16. 首页网格的真实实现与 cellWidth/cellPadding 改写（v0.61–v0.68，2026-11-20 14:00–14:35）

**Dart trampoline 崩溃根因（v0.61 修复）**

- 旧 stub 用 `blr` 调 original island，original 的返回地址落在 `libkpad_hyos.so`；Dart 栈遍历/GC 无法把该 PC 映射回 AOT code object → drawFrame 一跑就崩。
- 改为**纯尾跳**：`stp x9,x10,[x15,#-16]!` / 保存 NZCV+x11 → 计数 → 恢复 → `br original island`。不产生落在模块里的返回地址。v0.61 起 16 槽跑满 10 轮稳定（drawFrame/buildScope 持续累计）。

**首页组件普查（v0.64–v0.66）**

- 早期 16 槽（DeviceConfig/GridConfig/`_FixedChildSizeGridDelegate`/`RenderSliverGrid` 等）全部 0 命中——这些小 getter 被 AOT 内联。
- v0.64 用真实 build 入口后命中：`CellLayoutItem.build`=16、`GridCell.build`=29、`CellLayout._buildChildren`=2。
- **关键竞态**：census 在 `scan_thread` 里安装，而 `load_hyperceiler()` 在启动线程之前执行；首页会在这段时间建完，钩子错过首次 build。v0.66 把 `install_dart_census()` 提前到 `on_app_specialized` 的引擎加载之前，并加 0.5 ms 轮询线程；首次启动即命中全部 16 槽（CellScreen.build=1、CellLayout.build=2、CellLayoutItem.build=29、GridCell.build=93、_buildChildren=5、Workspace.build=1、HomePageState.build=1、calGridSize=3、_loadCellConfigFromController=6；drawFrame=147、buildScope=772）。

**布局公式（`CellLayout._buildChildren` @0x14df160）**

- 第三个参数 **x3 就是 GridConfig 对象**：
  - `+0x2b`（相对 tag 指针，实际对象 +0x2c）= **cellWidth（double，单位 dp）**，基线 125.0381
  - `+0x33`（+0x34）= cellHeight（double，dp），基线也是 125.0381
  - `+0x1b`（+0x1c）= columns（Smi 6）、`+0x23`（+0x24）= rows（Smi 4）
  - `+0x3b`（+0x3c）= 压缩指针 → padding 对象；payload 左/上 double 在 +0x7/+0xf
- 位置公式：`x = pad_left + cellWidth * col`，`y = pad_top + cellHeight * row`；padding 基线 ≈149.08 dp（428 px），不随 cellWidth 重算，所以只改 width 会让网格右移。
- 1 dp ≈ 2.869 px（基线 125.0381 dp ↔ 359 px 中心距）。

**v0.68 实测（pid 13704，`debug.kpad.cellw=142.9565`、`debug.kpad.cellpad=95.33`）**

- 图标中心 479/889/1299/1709/2119/2529 → **pitch 410 px**；左右边距 279/280 **完全对称**；时钟回到居中；行高不变（809..1168/1168..1527）。
- 对照：只设 cellw=411（dp）时 pitch≈1179 px、只剩 2 列可见——证明字段就是 cellWidth，只是单位 dp。
- 实现：`KPAD_CELLW_X3` 块挂在槽 4（`CellLayout._buildChildren`）入口；写 config+0x2b，`debug.kpad.cellpad>0` 时再写 padding 对象+0x7。`adrp` 后**必须**跟 `:lo12` add（v0.67 的 bug：缺 add 导致读到的 g_cfg_en 是页首字节，块永远跳过）。
- 报告：`KPADCFG en=… ptr=… seen=… patches=… enter=… pad_en=… pad_ptr=…`，seen 是改写前读到的基线 dp（125.0381）。

**下一步**

1. 微调 `cellw` 到 143.25 dp（≈411 px）；`cellpad` = (1048.4 − 6×cellw_dp)/2 ≈ 95.0。
2. 检查图标视觉尺寸是否随 cell 放大（icon View 347→399 px）；若 glyph 超出 192–201 目标，改 GridCell 的 iconSize/缩放字段。
3. 把该改写做成持久化开关（目前靠 `debug.kpad.*` + census=1 + 每次启动重建）；考虑只在 pad 6×4 布局生效，并加撤销路径。

**v0.72 收尾（默认开启 + 朝向守卫）**

- `CellLayout._buildChildren` 的 x3 里 `+0x1b` 是 **columns 原始 int**（实测 `cols_raw=0x6`、`rows_raw=0x4`），不是 Dart Smi；之前按 Smi 右移判断才失败。
- 最终守卫：`fcmp cellWidth > 120.0 dp` **且** `[x3+0x1b] == 6` 才改写；竖屏 4 列配置会自动跳过。
- 默认值编进模块：`cellw=143.30 dp`、`cellpad=94.50 dp`；`debug.kpad.padgrid=0` 关闭，`debug.kpad.cellw/cellpad` 可覆盖。Dart census 默认开启（`debug.kpad.dartcensus=0` 关闭）。
- 最终实测（pid 17917，v0.72，无 props 走默认）：图标中心 477/888/1299/1710/2121/2532 → **pitch 411 px**；左右边距 277/276 对称；时钟居中；10 轮稳定，`KPADCFG enter=5 patches=5 seen=125.0381 cols_raw=6`。
- 部署/验证流程：构建 → 重启 `tools/fileserve.py`（长驻进程会发旧文件）→ MT root `toybox nc … > module.so` → `pkill -9 -f usap64` → `am force-stop` + `am start HOME`（第一次可能不生效，再 `am start` 一次）→ `android_ui_describe` 看 `icon_icon` 的 centerX 间距。

### 17. ① 首行 y 的正解：GridOccupiedCellDelegate.performLayout 内部 splice（v0.96，2026-11-24）

**结论：首行 y 是布局算出来的，唯一有效做法是在算完之后改帧槽。** 之前所有输入侧尝试（rules+0x30/+0x10、padding 对象 +0x10、引擎 view padding、platform inset）都无效。

**上游机制（HyperCeiler OS4 布局适配，PR #1724/#1731/#1686）**

- 文件：`app/src/main/cpp/targets/home/home_workspace_geometry.h`（`inset_workspace` / `inset_workspace_frame`）、`home_dynamic_layout.h`（`workspace_frame` 指令模式匹配）、`home_layout_dart_arm64.S`（splice 桩）。
- 做法：在 `GridCellDelegate.performLayout` / `GridOccupiedCellDelegate.performLayout` 的**函数体内部**替换 16 字节，跳到一个保存全部 caller-saved 寄存器、改 Dart 栈帧标量槽、再重放原指令的 island。不改任何共享对象，不做 Dart 调用/分配。
- 寄存器约定：Dart 栈在 **x15**（不是 sp）；x16/x17 scratch；x28 压缩指针堆基址；x29 当前帧。

**本机匹配结果（libapp.so 30,385,608 B / md5 784d07f6…，launcher RELEASE-8.01.02.9259）**

用 `home_dynamic_layout.h` 的 `workspace_frame()` 原样跑：

| 函数 | va | 结果 |
|---|---|---|
| `GridOccupiedCellDelegate.performLayout` | `0x15e599c` | **完全命中**；帧槽 width=-96 / height=-88 / x=-80 / info=-16 / out_x=-112 / out_y=-104；patch=`0x15e5bd0`（xy run + 56） |
| `GridCellDelegate.performLayout` | `0x15e6138`（size 0x5cc） | 命中但 bounds run 的 grid 槽是 -16、origin/grid run 是 -8；其 `y` 槽（-64）存的是**单元格内容居中偏移** `(cellH-icon)/2 - cellH/2`，不是网格原点 → 不可用于整体下移 |

**occupied delegate 的关键代码（0x15e5b98 起）**

```
15e5b98 ldur d0,[x29,#-0x60]   ; cellWidth  (dp)
15e5b9c ldur d1,[x29,#-0x58]   ; cellHeight (dp)
15e5ba0 ldur d2,[x29,#-0x50]   ; x (padding left, dp)
15e5ba4 ldur x0,[x29,#-0x10]   ; info
15e5bac ldur x2,[x0,#0x37]     ; col
15e5bb0 scvtf/fmul/fadd        ; out_x = x + col*width
15e5bc0 ldur x2,[x0,#0x3f]     ; row
15e5bc8 fmul d5,d4,d1          ; out_y = row*height   ← 原点 y = 0
15e5bcc stur d5,[x29,#-0x68]   ; out_y 槽 = -104
15e5bd0 ldr x0,[x26,#0x78]     ; ← patch 点（重放安全：纯 load/cmp）
```

- 帧值单位是 **Flutter 逻辑像素（dp）**，不是物理 px。本机密度 2.86875（32.0697 dp ↔ 92 px）。
- 首行 92 px 来自网格**父级**（状态栏），不在这个 delegate 里；所以给每个 cell 的 out_y 加 delta，效果 = 整个网格下移，最后一行的位置也整体下移。

**模块实现（`src/hyos_probe.cpp`）**

- `hc_cellshift_body(frame)`：读 `frame-96/-88` 的 width/height，与模块自己的 `g_cfg_bits/g_cellh_bits` 比对（135.0 / 98.5），命中才把 `frame-104`（out_y）加 `g_cellshift_bits`。**不 deref 任何指针**，所以不会像写 shared double 那样把布局写坏。
- `hc_cellshift_entry`：`sub sp,sp,#704`，保存 x0-x15/x18/x30 + q0-q31，`mov x0,x29; bl hc_cellshift_body`，恢复后 `br g_cellshift_original`（`dart_clone_hook` 建的重放 island）。
- 安装：`install_cellshift_splice(base)` 校验 `0x15e5bd0` 四个字（`f9403f40 f952b000 f9402370 6b10001f`）后 `dart_clone_hook`；版本不符直接拒绝。
- 默认值：`debug.kpad.cellshift=10.8`（dp，**已固化**；0 关闭），`debug.kpad.padtop` 默认改为 **0**（不再写 rules；否则转屏后 43 dp + splice 叠加会到 154 px），`cellpad` 默认 **118 → 115 dp**（首列图标左缘 436 px = 14.49%，参考 14.53%）。
- 实测（无任何 setprop，冷启动）：cellTop **123**、pitch 387、cellW 375、cellH 283、图标顶 **9.44%**（1880 高）、首列图标左缘 **14.49%**，5 行配置不变；转屏后仍 123（padtop 已归零，无叠加）；竖屏守卫正确不生效（仍 338 / 376）。
- 排障通道：`logcat -s KPAD_HYOS | grep cellshift` 每轮打印 `hits/applied/w/h/y`；socket 上报（`net_report`）在 adb reverse 下会丢载荷（连接到达但 0 字节），以 logcat 为准。

**转屏副作用（2026-11-24 16:25 查清机制）**：`shared_prefs/launcher_sharedpreference.xml` 里的 **`is_vertical_data_in_db_on_desktop_mode`** 是开关——竖屏往返一次后 launcher 把它写成 `true`（含义：库里的坐标按竖屏解释），回到横屏就按 4 列重排 `favorites`（实测 cellX 只剩 0-3），且会持久化；14:15 当时它恰好是 `false`，所以 6 列保住了，**这不是代码修复，是状态恰好正确**。隔离实验（关掉 splice、恢复 14:15 的 `padtop 43`）下竖→横仍掉 4 列，证明与本次 splice 无关。恢复：把 14:09 的 prefs 快照（`is_vertical...=false`）写回 + `kdb_new` 的 6 列 DB 写回（`build/kdb_install2.sh` + `build/pf_fix.sh`），再 `pkill -9 -f 'usa[p]64'`；launcher 在横屏下读到 6 列数据后会把该 flag 自己写回 `false`（已实测）。彻底修需要让 launcher 不再按该 flag 转换（新 RE 工作，未做）。

### 18. v0.97 精简与启动开销（2026-11-24）

**目标**：只保留产出当前布局所必需的钩子，把诊断探针变成 opt-in，并去掉每帧/每 binder 调用的额外成本。

**默认保留**
- Dart 槽位 4（`CellLayout._buildChildren`）：网格 config 改写（cellw/cellpad/rows/cellh/icon/dockmargin/portrait 全在这个块里）。
- 静态 splice：`cellshift`（occupied delegate out_y）与 `indspace`（指示器间距）。
- 按需才装：槽 6（wsdump）、槽 14（padtop 每帧写 / rows restore）、槽 16（widgetfree）、槽 18（padtop rules 写）；这些由对应属性或 `probes=1` 触发。

**默认不再做**
| 项 | 原成本 | 处置 |
|---|---|---|
| 19 个 Dart 槽位（含 drawFrame、buildScope 等热函数） | 每帧数百次 stub 进出 | 只留槽 4；`probes=1` 恢复 19 槽（实测 bound=19） |
| `IPCThreadState::transact` + `AIBinder_transact` binder 探针 | 每次 binder 调用 | 默认不装；`probes=1` 或 `hcsreply=1` 才装 |
| 12 个 Rust 钩子 + 最长 30 s 的 image 轮询 | 每 cell 调用 / 启动阻塞 | 默认跳过；`probes=1` 或任意 `rcx/rcy/rcw/rgh/rcomp/rprov/dp2px` 才启用（实测 fp=14/14、12 钩子装上） |
| `probe_rules_object()`（381 MB 扫描，8 轮） | 实测约 37 s | 仅 `padtop>0` 或 `probes=1` 时跑 |
| `scan_cb` late scan（87 段 / 381 MB，逐字扫描） | 实测约 37 s | 仅 `probes=1` |
| ~~HyperCeiler 引擎 dlopen + `native_init`~~ | 每次 launcher 启动、引擎自带的 hooks/线程 | **不能跳过**（见下方文件夹回归） |
| `net_report` socket 上报（每轮 6 条） | 每次启动 ~18 次连接 | 全部改为 `probe_report`，`probes=1` 才发 |
| `maps_have("libapp.so")` 30 s 等待 | 最坏 30 s | 改为等 `g_hooks_base`（census 发布），上限 2 s |
| on_app_specialized 里的 prefs 诊断 dump | 每次启动读文件+打印 | 删除 |
| cellshiftB（已停用路径） | 死代码 | 删除（helper/stub/常量/全局） |
| 模块 .so 的 DWARF/.symtab | 1,078,872 B | `llvm-strip --strip-debug` → **379,432 B**（-74%） |

**cellshift 桩**：加“先查 `g_cellshift_en` 的轻量路径”（只保存 x9-x11+nzcv），关闭时不再压 704 B 栈帧、不再调 helper；同时补上 NZCV 保存/恢复（原实现依赖 patch 点后紧跟 `cmp`，属于隐式假设）。

**实测**（无 setprop，冷启动）：
- 日志时序：`rules scan skipped` 在进程启动后 ~0.2 s（原 ~44 s），`report round=0` ~1.7 s（原 ~40 s）；`engine skipped`、`late scan skipped (probes off)`。
- 布局不变：6×5、`cellTop=123`、`iconLeft=436 px (14.49%)`、pitch 387、cellH 283。跳过引擎 `native_init` 的对照实验（`/data/local/tmp/kpad_skip_init`）布局逐项一致。
- `probes=1` 回归：`bound=19`、binder 钩子、Rust fp=14/14、late scan 正常执行、引擎加载。
- 部署库 md5 `6e32f5244a302e2c2dca7ded2619a37a`（v0.97 / versionCode 74），zip `dist/kpad-grid-hyos-hc-v74.zip`。

**⚠️ 引擎不能跳过（2026-11-24 17:10，文件夹回归）**：v0.97 一度把引擎加载默认关掉。A/B 实测（同一文件夹、同一网格）：
- 无引擎：`com.miui.home:id/folder` 的 ImageView 被撑满整个 cell（387×282，非方形），预览小图标挤在左上角，文件夹看起来又宽又扁、图标错位/重叠；
- 有引擎（`probes=1`）：文件夹恢复为方形图标（约 174×174），预览居中，标签位置正常。
- 结论：HyperCeiler 引擎除了 HCL4 通道，还负责文件夹视图按 icon 尺寸渲染；**`load_hyperceiler()` 必须保持默认调用**。其余精简项（槽位、扫描、binder/Rust、strip）不受影响。

### 19. 2026-11-27 迭代汇总（v82–v86）

- **`v82`（`v0.105-lean`）文件夹垂直对齐**：反汇编 `GridController.iconTopPadding` 确认文件夹读取 `IconConfig.iconTopPaddingPx`（`wrapper+0x1f`），该值原停留在 4 行原厂 `33.48 dp`，导致文件夹下沉 38 px。在 `CellLayout._buildChildren` 入口重写 `wrapper+0x1f` 为 `(cellh - iconsize) / 2 = 20.25 dp`（`debug.kpad.icontop`），文件夹与普通图标严格平齐。
- **`v83`（`v0.106-lean`）修正 `PadRowColHandler.handle` 偏移并对齐竖屏 iPad mini 7**：修正 `pad_rows_va` 指向 `+0x0c`（`mov x2, #4` 横屏行数：`0x1b999cc` / `0x1cabd34`）而非 `+0x04`（竖屏列数），恢复原生横屏 `6×5`（`launcher_rotatable6x5.db`）与竖屏 `4×6`；按真机 iPad mini 7 竖屏 `4×6` 比例新增独立竖屏参数（`pcellw=123.3`、`pcellpad=81.07`、`pcellh=129.5`、`piconsize=56.0`、`picontop=36.75`、`ptoppad=76.5 dp`）。
- **`v84`（`v0.107-lean`）适配原生 `6×5` 窄格宽门槛**：原生 `6×5` 原厂 `cellWidth` 为 `100.03 dp`，低于旧门槛 `120.0 dp`；将 `g_cfg_min_bits` 下调为 `80.0 dp`（`0x4054000000000000ULL`），同时覆盖横屏 `6×5`、横屏 `6×4` 与竖屏 `4×6`，并排除窄文件夹子网格。
- **`v85`（`v0.108-lean`）彻底修复旋转图标重叠与 4 列写坏数据库**：定位 `GridOccupancyController.onOrientationChanged` 调用 `LayoutTransformRuleGridChanged`（仅支持 `6×4 ↔ 4×6` 24 格块交换）导致 `6×5 → 4×6` 刷入重叠坐标并卡死 `is_vertical_data_in_db_on_desktop_mode=true`。新增 `orient_reflow_va`（`0x918194` / `0xa7bb2c`，`0xb50000a0 -> 0x14000003`）在 `rows>=5` 时跳过写库重排路径并仍返回 `true`（`debug.kpad.rotreflow=1` 可恢复原厂行为），同时将 `g_cloned_pages` 扩容至 `64`。
- **`v86`（`v0.109-lean`）全面重构与缺陷修复**：移除 ~4,200 行已废弃实验代码，修复 `hc_build_children_entry` 中未保存 `x5`/`d2` 寄存器的 ABI 隐患，将 `rowcol`/`indspace` 静态补丁移入 `install_dart_census()` 消除冷启动竞态，以 `__ATOMIC_RELEASE/ACQUIRE` 同步 `g_hooks_base`，移除正常启动的 `LOG_ID_CRASH` 镜像刷屏与 15 秒轮询线程，并改用 `-ffunction-sections -fdata-sections -Wl,--gc-sections` + `--strip-unneeded` 编译。

### 20. 桌面图标真正放大：`ShortcutConfigManager.initConfig` 快照 splice（v1.0.1，2026-11-27）

**现象**：`debug.kpad.iconsize=63` 时日志确认模块已写入（`dart icon=63.00`），但桌面普通图标纹丝不动（仍 166 px = 原厂 58.07 dp），只有**文件夹**变大。也就是说 v1.0.0 的图标参数对普通 App 图标从未生效。

**原因（在 8.01.03.308 上核实）**：图标尺寸的控制链是三段，模块只挂在最后一段：

| 环节 | 位置 | 说明 |
|---|---|---|
| 源头 | `PadCellSizeHandler.calculateIconSize` @`0x18458d4` | 平板专用：`mmToPx(10mm)/density × iconSizeScaleMap[档位] × 密度档系数`，原厂结果 58.06986 dp |
| 消费方 | `IconConfigHandler.handle` @`0x1cacb2c` | 平板分支直接取上面的值写进 `context+0x77` 与 `iconConfig+0x17/+0x1f` |
| **快照（卡点）** | `ShortcutConfigManager.initConfig` @`0xdd18a0` | 由 `GridController._onActiveGridConfigChanged` 调用，读 `currentConfig().iconConfig(+0x6b).iconSize(+0x17)` 存进全局单例 `config+0x7/+0xf`（launcherIconWidth/Height） |
| 渲染 | `ShortCutCommonMixin.launcherIconWidth` @`0x181f25c` | 非 Dock 容器 → 读**快照** `config+0x7`；Dock 容器（`container` ∈ -101..-106）→ 读 `_dockGridConfig().iconConfig+0x17`；解码 `IconCacheV2.getDesktopIconImageSize` 读 `GridController.iconConfig()+0x17 × getIconScale()` |

`CellLayout._buildChildren` 排在 `initConfig` **之后**，所以 v1.0.0 在 `_buildChildren` 里写 `iconConfig+0x17` 只能影响之后才读它的文件夹/Dock，改不到已经锁定的快照。

**做法**：在 `initConfig` 读取点做 16 字节 splice（`snap_va`，8.01.02.8604/9259 = `0xd0f4d0`，8.01.03.308 = `0xdd19f4`），被替换的 5 字特征 `b846b001 8b1c8021 fc417020 fc1a83a0 fc42b001` 两版**逐字相同**：

```
ldur w1,[x0,#0x6b] ; add x1,x1,x28,lsl#32 ; ldur d0,[x1,#0x17]   ← 前 3 条在桩里重放
stur d0,[x29,#-0x58]                                             ← 第 4 条被 16 字节跳转覆盖，桩末尾重放
```

桩 `hc_snap_entry`：重放读取 → 在 Dart 栈（x15）上存 x9–x11/NZCV/q1–q2 → 守卫（`x0`/`x1` 是合法指针、原值 20<iconSize<120、cellWidth>80 dp、列数 6/4）→ 6 列取 `g_icon_bits`（横屏 `iconsize`），4 列取 `g_p_icon_bits`（竖屏 `piconsize`）→ 写 `iconConfig+0x17` 与 `config+0x77`（`snaplive=0` 可跳过）→ `d0` 换成目标值 → 打点 → 尾跳回 `site+16`。无调用、无分配、`x0` 保持。

**实测（REDMI K Pad 2，8.01.03.308）**：

| 设置 | 图标 | 占屏宽 | 备注 |
|---|---|---|---|
| 原厂 | 166 px | 5.52% | — |
| `iconsize=60.7`（现默认） | **174 px** | 5.79% | 与 v74–v80 的 iPad 标定一致 |
| `iconsize=63` | 181 px | 6.02% | 超出 iPad 比例 |

- `flutter` 日志证明快照被改写：`ShortcutConfigManager initConfig complete: launcherIconWidth=58.0`（原为 `58.0698601087758`）。
- 模块日志：`snap: splice installed ...`、`ready ... snap=2/2(60.70)`。
- 标签完整：12 dp 标签字形高 31–32 px 与基线一致（8× 放大逐字确认「未成年人模式」无裁切）；最紧的第 3 行字形底距格底 8.6 px。
- 竖屏 56 dp 未改（`piconsize`），实测 161 px，与 iPad mini 7 参考比例一致。
- 转屏往返（横→竖→横）后 `6×5` 布局与 Dock 内容完整，`orient_noreflow` 生效。

**已知取舍（已在 §21 解决）**：图标变大后若 Dock 同步跟涨到 `60.7 dp`，在 8 个图标时末位会逼近玻璃圆角；§21 通过 Dock 独立解耦解决。

**回滚**：`setprop debug.kpad.iconsnap 0`（保留其余功能）或把 `/data/local/tmp/kpad_backup/libkpad_hyos.so.v86` 拷回模块目录。

### 21. Dock 图标解耦、高度字段同步与横屏水平居中（v1.0.1 收尾，2026-11-27）

1. **Dock 图标尺寸独立解耦（`install_dockicon_patches`）**：
   - Dock 的尺寸/布局/背景计算几乎全部通过 `HotSeatsConstants2._dockGridConfig`（`8.01.02`: `0x9e32dc`，`8.01.03.308`: `0x9da2ec`）取到 `GridConfig` 后紧接着读 `iconConfig+0x17`（`ldur w1,[x0,#0x6b]; add x1,x1,x28,lsl#32; ldur d0/d1,[x1,#0x17]`）。
   - 在 `libapp.so` 可执行段尾部对齐零区写入 32 B 蹦床（分别跳向纯叶子桩 `hc_dock_d0_entry` / `hc_dock_d1_entry`），扫描并将全部匹配调用点（`8.01.02` 共 76 处、`8.01.03.308` 共 57 处）的第三条指令替换为 `bl tramp`。
   - 桌面与文件夹保持 `60.70 dp`（`175×175 px`），横屏 Dock 独立收敛为 `debug.kpad.dockicon=58.0 dp`（实测 `167×167 px`、胶囊高 `222 px`），竖屏 Dock `debug.kpad.pdockicon=56.0 dp`（实测 `162×162 px`）。
2. **`GridConfig+0x4b`（`dockHeightPx`）同步**：
   - 过去只改 `iconConfig+0x17` / `config+0x77` 而未写回 `GridConfig+0x4b`，导致 `GlobalHotseatWindowManager.dockWindowHeight`、`_DockLightContentState._stableHeight`、`HotSeatsConstants2.hotSeatsHeight` 等仍按原厂 `78.39 dp` 分配窗口与 inset。
   - 在 `hc_build_children_entry` 与 `hc_snap_entry` 中按 `dockicon × 1.35`（横屏 `78.30 dp`、竖屏 `75.60 dp`）同步更新 `[x3/x0, #0x4b]`。
3. **移除空转 `debug.kpad.dockmargin=0.0`**：
   - 反汇编 `GridController.hotSeatsMarginBottom` 证实原生 `6×5` 下 `padding.bottom` 本来即为 `0.0`，底边距完全来自 `screenMarginBottom()`（实测 `48 px = 2.55%` 屏高，与 iPadOS 悬空 Dock 一致），移除无用写入。
4. **横屏水平外边距严格居中**：
   - 原 `cellpad=115.0 dp` 时 `2×115 + 6×135 = 1040.0 dp < 1048.54 dp`，导致左 `437 px` / 右 `461 px`（整体偏左 `12 px`）；将 `cellpad` 调整为 `119.27 dp` 后左右外边距严格对称。

### 22. 免维护自动扫描、全量标签字重解析与旋转状态根治（v1.4.0，2026-12-05）

1. **ARM64 自动扫描器与 VA 缓存（`src/dart_scanner.cpp`）**：
   - 使用固定长度 ARM64 指令窗口与调用点特征在内存中自动扫描 `libapp.so` 与 `libapp_launcher.so`，并通过 `test_scanner_arm64` 验证在 `8.01.02.8604`、`8.01.03.308`、`8.01.03.311` 三个版本上全部命中。
   - 扫描结果按 `build_id` 缓存至 `kpad_va_cache.bin`，桌面热重启或常规重启直接秒级命中缓存，仅在桌面升级或 `libapp.so` 变更时触发一次重扫。
2. **静态 `FontWeight` 与 `MiSans` 对象池解析（全 13 处标签）**：
   - 通过扫描 `FontWeight` 阶梯（`cmp x1,#0x1f4/#0x258/#0x2bc`）静态提取 `w500` / `w600` / `w700` 对象池偏移，再通过与 `w600` 成对的 `stur wR,[xB,#0x23]` + `stur wR2,[xB,#0x13]` 唯一反推出 `"MiSans"` 字体名池偏移，冷启动即一次性改写全部 13 处桌面/文件夹与小组件标签（摆脱对硬编码偏移表的依赖）。
3. **旋转状态标记原子同步与冷启动自愈（`split_layout.cpp` + `hyos_probe.cpp`）**：
   - 在 `kpad_orient_dispatch` 中新增 `kPhaseGetOrientKey`、`kPhaseSaveOrientPref`、`kPhaseColdSyncKey`、`kPhaseColdSyncSave` 阶段，调用 Dart `GridController.getDbDataOrientationPreKey` / `saveDbDataOrientationValue` 将 `is_vertical_data_in_db_on_*_mode` 与当前活动布局对齐；当 Dart 侧不可用时自动回退到 `kpad_split_sync_pref_xml` 直接同步偏好 XML。
   - `split_layout.cpp` 启动时检查数据库 `spanX` / `cellX` 越界（`max_col_extent()`）并执行冷启动自愈（日志 `split: cold-start self-healed ...`），消除升级/切屏后残留错位。

### 23. 冷启动 `loadData` 抢跑对齐与横屏第 2 页第 5/6 列护栏（v1.4.1，2026-12-05）

- **问题根因**：横屏 `6×5` 下重启设备时，桌面冷启动初期可能先以竖屏 `4×6` 触发 `LauncherModelManager.loadData`，随后才回调 `checkPadDataOrientationWhenLoading`。原厂 `DataClassifier.flushPosInvalidItems` 会在 `loadData` 末尾提前把 `cellX >= 4` 的图标（如第 2 页 `(4,0)`、` (5,0)`）驱逐挤入前 4 列并写回数据库，导致随后的冷启动切屏把被挤坏的坐标当成横屏基线覆盖进 sidecar。
- **根治方案**：
  - `dart_scanner.cpp` 新增 `LauncherModelManager.loadData` 24-word 特征扫描（`load_data_va`，`kVaCacheVersion` 升至 `4`）。
  - `hyos_probe.cpp` 在 `LauncherModelManager.loadData` 入口挂钩 `hc_load_data_entry` -> `kpad_pre_load_data` -> `kpad_split_pre_load`，在桌面读取 SQLite 之前先完成跨方向数据库与 `is_vertical_data_in_db_on_*_mode` 预对齐，彻底避免 `flushPosInvalidItems` 误驱逐。
  - `split_layout.cpp` 在冷启动 Case C 额外增加 `protect_old_sidecar` 护栏：若旧方向 sidecar 原有第 5/6 列（或竖屏第 6 行）图标而当前活动库已被截断，则拒绝覆盖旧方向 sidecar。

### 24. 竖屏升级为 iPad mini 纯图标 `5×6` 网格（v1.5.0，2026-12-06）

- **网格补丁**：`PadRowColHandler.handle` 中竖屏列数位于 `pad_rows_va - 0x08`（`mov x0, #4` = `0xd2800080` → `mov x0, #5` = `0xd28000a0`）。`dart_scanner.cpp` 新增 `pad_port_cols_va` 自动解析（`kVaCacheVersion` 升至 `5`），`hyos_probe.cpp` 通过 `debug.kpad.pcols` 控制（默认 `5`，设 `4` 可回退 `4×6`）。
- **汇编与热切换兼容**：`hc_build_children_entry`、`hc_snap_entry`、`hc_dock_d0_entry`、`hc_dock_d1_entry`、`hc_toppad_entry`、`hc_p_dockh_entry` 全部同时识别 `4` 列与 `5` 列为竖屏；`GridController.saveDbDataOrientationValue` 原厂仅以 `cols == 4` 判定写入 `is_vertical_data_in_db_on_*_mode = true`，因此 `kpad_orient_dispatch` 传给 Dart 的参数保持 `cols == 6 ? 6 : 4`。
- **独立布局升级重排**：`split_layout.cpp` 新增 `orient_meta` 表记录各向列/行数，检测到竖屏从 `4×6` 升级到 `5×6`（或切换 `pcols`）时自动按新网格顺序重排，并同步扩展 `find_active_db` 按最新修改时间识别 `launcher_rotatable*.db`。
- **竖屏 `5×6` 几何默认值**：`pcellw=96.0`、`pcellpad=87.67`、`pcellh=130.0`、`piconsize=58.5`、`picontop=35.75`、`ptoppad=84.0`、`pindh=44.0`（Dock 为 `pdockicon=58.5`、`pdockh=86.0`、`pdockhmargin=41.0`、`pdockminh=64.0`），与 iPad mini 实拍 5×6 纯图标页居中收拢比例一致（8 图标 Dock 满尺寸时第 6 行底→Dock 顶≈10.6%）。

### 25. 抽屉箭头隐藏、纯图标 iPadOS 彻底对齐与手势条沉浸（v1.6.0，2026-12-09）

- **新增 4 项跨版本扫描目标（`kVaCacheVersion = 6`）**：
  - `hidearrow_va`：`LauncherIndicatorState._getCurrentIndicatorType` 尾部 `mov x0, #2` → `mov x0, #0`（`8604=0x113290c`, `308=0x1091630`, `311=0x1090510`），隐藏抽屉模式上箭头 `^` 且不影响上滑开抽屉；单页自动隐藏，多页常驻圆点。
  - `dot_size_va[2]`：`_DotsIndicator._buildDotWithOpacity` 非激活/激活两处 `Size` 加载点改写为 `6.0 dp` 圆点（`debug.kpad.dotsize`）。
  - `dock_radius_va`：Dock 背景布局计算 `fmov d1, #16.0` 改写为 `10.0 dp`（`debug.kpad.dockradius`），与 `kpad_ios_glass` 同心对齐。
  - `screen_mb_va`：`GridController.screenMarginBottom + 0x28` 挂载 `hc_screen_mb_entry`，将横/竖屏 Dock 底边距（`dockbottom=18.0 dp` / `pdockbottom=16.0 dp`）与系统手势条解耦。实测开启 `hide_gesture_line=1` 后，Dock 仍稳定悬空于距底边 `52 px`（`2.77%`，对照 iPadOS 参考 `2.78%`）。
- **横屏纯图标 `6×5` 对齐实测（`3008×1880`，`after_land.png`）**：
  - `cellh=94.0`、`cellshift=8.5`、`dockh=84.0`、`lindh=36.0`、`indspace=6.0`、`dockbottom=18.0`。
  - 实测 Row 1 顶 `164 px`（`8.72%`），Row 5 底 `1399 px`（`74.41%`，iPadOS 参考 `73.96%`），Row 5 → Dock 顶 `207 px`（`11.0%`），Dock `1606..1828 px`（`222 px` / `11.8%`），底边距 `52 px`（`2.77%`）。
- **手势条沉浸与条宽 RRO**：新增 `KpadIosGestureFrameworkOverlay.apk`（`navigation_bar_height=0dp` / `navigation_bar_height_landscape=0dp`）与 `KpadIosGestureSystemUIOverlay.apk`（竖屏 `navigation_home_handle_width=190dp` / 横屏 `267dp`），在 `service.sh` 提权启用。

### 26. v1.6.0 `/product/overlay` 并发挂载踩坑与 v1.6.1 隔离修复（2026-12-09）

- **故障现象**：v1.6.0 重启卡死无法正常开机。对比启动日志发现 `kpad_ipados_grid` 于 `13:58:37` 先挂载了 `tmpfs` `/product/overlay`（内含 0 字节 `touch` 占位文件 + 逐文件 `--bind` 子挂载），2 秒后 `kpad_ios_statusbar` 于 `13:58:39` 无条件执行非递归 `mount --bind /product/overlay /dev/.kpad_po_orig`，剥离了全部子挂载并只暴露出 0 字节占位文件，随后以同样的 `tmpfs` 重挂导致 `/product/overlay` 下全部 52 个系统 RRO APK 变成 0 字节（且 `[ -r ... ]` 仅检查可读性未判非空，误报 `ok`）。
- **修复方案（v1.6.1）**：
  1. 两份手势条 RRO 改挂至独立的 **`/vendor/overlay`**（上下文 `u:object_r:vendor_overlay_file:s0`，目录属主 `0:2000`），不再触碰 `/product/overlay`。
  2. 两份 RRO 均改为可变覆盖（`isStatic="false"`、`priority="100"`、`extractNativeLibs="false"`），由 `service.sh` 在 `sys.boot_completed=1` 后通过 `cmd overlay enable` + `set-priority highest` 启用，降低早期启动风险且优先级高于静态 `/product/overlay/DevicesOverlay.apk`。
  3. `post-fs-data.sh` 改用递归 `mount --rbind`、`make_private_mount` 显式检查返回码，并用 `[ -s ... ]`（非空校验）验证自身及原厂 `/vendor/overlay` 文件后再完成挂载。
  4. **限定符去重踩坑（v1.6.2）**：`aapt2 link` 默认会去重不同限定符下相同数值的资源，导致 `values-sw573dp` 等被剥离，被原生 `GestureLineOverlay.apk` 的 `(sw573dp) 16dp` 反超；加上 `--no-resource-deduping` 并补齐 `sw573dp`/`sw600dp`/`sw720dp`/`sw900dp` 等限定符及 `navigation_bar_height_portrait` 后，`NavigationBar0` 沉浸 `0dp` 生效。
  5. **v1.6.3 精简**：移除两份系统手势条 RRO 挂载与 `service.sh` 启用逻辑，不改动系统小白条，仅保留桌面指示器隐藏/圆点对齐、iPadOS 网格/Dock 圆角及 `screenMarginBottom` 解耦。
  6. **v1.6.4 Dock 饱满度与 iPadOS 26 胶囊圆角**：扩展 `install_dockradius_patch` 支持最高 `30.0` 的 `fmov d1` 编码，默认 `dockradius=22.0`、`dockh=87.0`、`pdockh=88.0`，对齐 iPadOS `~13%` Dock 高度与 iPadOS 26 胶囊大圆角。
  7. **v1.6.5 左右外边距与 Dock 胶囊水平内边距对齐**：横屏 `cellw=144.0`、`cellpad=92.27` 使首/末列图标外边距达 `12.77%`（对齐 iPadOS 实拍 `12.81%`）；并在 `dock_radius_va + 0x20` 将 `fdiv d6, d3, d0` 改写为 `fmov d6, d3`（`debug.kpad.dockedge=1`），将 Dock 胶囊水平内边距由 `5.1 dp` 扩至 `10.2 dp`（总留白 `15.3 dp` ≈ 垂直 `14.5 dp`）。

### 27. Dock 图标间距对齐 iPadOS 与横屏主网格居中收拢（v1.6.6，2026-12-09）

- **`paddingRatio` 内联签名**：HyperOS 在每个 Dock 单格处内联计算 `itemWidth = iconSize + (iconSize × paddingRatio) / 2.0`——`8604` 版 20 处、`308 / 311` 版 16 处，全部紧跟在 `bl _dockGridConfig` 之后，且逐字共享同一段 8 指令序列与同一个池常量（各版仅一组池字，零变体）：

  ```text
  ldur w1, [x0, #0x6b]        0xb846b001   _dockGridConfig().iconConfig（压缩指针）
  add  x1, x1, x28, lsl #32   0x8b1c8021
  ldur d0, [x1, #0x17]        0xfc417020   Dock iconSize —— dockicon 的改写点 p[-1]
  add  x17, x27, #P, lsl #12  (p[0] & 0xFFC003FF) == 0x91400371
  ldr  d1, [x17, #O]          (p[1] & 0xFFC003FF) == 0xfd400221   paddingRatio —— 补丁点 p+1
  fmul d2, d0, d1             0x1e610802
  fmov d0, #2.0               0x1e601000
  fdiv d1, d2, d0             0x1e601841
  ```

  | 桌面版本（`libapp.so` md5） | 命中数 | `p[0]` | `p[1]` | 池偏移 | `p[-3]` 文件偏移范围 |
  |---|---|---|---|---|---|
  | `8.01.02.8604`（`784d07f6…`） | 20 | `0x91405371`（`#0x14, lsl #12`） | `0xfd407a21`（`#0xf0`） | `0x140f0` | `0x9e6b60`–`0x1757558` |
  | `8.01.03.308`（`71f0f0c5…`） | 16 | `0x91408771`（`#0x21, lsl #12`） | `0xfd431a21`（`#0x630`） | `0x21630` | `0x9d9218`–`0x184f6c8` |
  | `8.01.03.311`（`9369282d…`） | 16 | `0x91408771`（`#0x21, lsl #12`） | `0xfd431a21`（`#0x630`） | `0x21630` | `0x9d9208`–`0x184e0a4` |

  全部命中点均位于可执行 `PT_LOAD` 段内（两版均 `p_vaddr == p_offset`），落在 `dart_scanner` 给出的 `[min_va, max_va]` 扫描范围中；签名后紧随 `ldur d2, [x29, #0x1c]` 与 `0x1e612843`。
- **实现**（`install_dockgap_patches()`）：运行时线性扫描可执行段 `[min_va + 12, max_va − 20]`，命中后用 `clone_page_write` 把 `p[1]` 原地替换成 `fmov d1, #imm`。`fmov` 立即数编码有限，`debug.kpad.dockgap` 在 `0.4375`（`0x1e6b9001`）–`0.625`（`0x1e6c9001`）共 7 档中取最接近值，默认 `0.5625`（`0x1e6c5001`），`-1` 关闭。以首次命中的 `(p[0], p[1])` 作池字基准、后续命中必须完全一致，防止误伤形似序列；不新增缓存字段、不改 `ResolvedProfile`。两版分别触及 13 / 11 个独立代码页。
- **调用顺序铁律**：必须在 `install_dockicon_patches()` 之前——后者的锚点正是同一个 `bl _dockGridConfig`，并把 `p[-1]`（`0xfc417020`）改写成 `bl tramp`；顺序颠倒则 `dockgap` 匹配数归零。与 `install_dockheight_scale_patches()` 的特征码不同（其池加载目标是 `d2`，`0xfd400222`），补丁字互不重叠。日志断言：`dockgap: patched 16 sites (ratio=0.5625 word=0x1e6c5001)`（`308 / 311`）或 `20 sites`（`8604`）。
- **`dockgap` 与 `dockedge` 的联动**：记 `G = itemWidth − iconSize = iconSize × ratio / 2`（相邻图标净间距），`edgeSpacing = G / 2`（原厂 `fdiv d6, d3, d0`；`dockedge=1` 改写为 `fmov d6, d3` 即不除 2），图标在单格内居中，故玻璃边到首/末图标 = `edgeSpacing + G / 2`（v1.6.5 的 `15.3 dp` 与此吻合）：

  | 配置 | 净间距 `G` | `edgeSpacing` | 玻璃→图标 | 上下内留白 |
  |---|---|---|---|---|
  | 原厂（`ratio ≈ 0.3517`，`edge = 0`） | `10.20 dp`（`0.175×`） | `5.10 dp` | `10.20 dp` | `14.5 dp` |
  | v1.6.5（`ratio ≈ 0.3517`，`edge = 1`） | `10.20 dp`（`0.175×`） | `10.20 dp` | `15.30 dp` | `14.5 dp` |
  | **v1.6.6（`ratio = 0.5625`，`edge = 0`）** | **`16.31 dp`（`0.281×`）** | `8.16 dp` | **`16.31 dp`** | `14.5 dp` |
  | `ratio = 0.5625` + `edge = 1` | `16.31 dp`（`0.281×`） | `16.31 dp` | `24.47 dp` | `14.5 dp` |

  `paddingRatio` 扩大后若仍保留 `dockedge = 1`，左右内边距会涨到 `24.5 dp`（`70 px`），头重脚轻，所以 v1.6.6 把 `dockedge` 默认值回退为 `0`（仅显式 `=1` 开启）。
- **横屏主网格居中收拢**：`cellw 144.0 → 131.0`、`cellpad 92.27 → 131.27`（`2 × 131.27 + 6 × 131.0 = 1048.54 dp` 精确居中）。首/末列图标外边距 `cellpad + (cellw − iconsize) / 2 = 166.42 dp = 477 px`，即 `12.77% → 15.87% W`（iPad mini `15.5%–16.8%`）；水平净间距 `131.0 − 60.7 = 70.3 dp`（`≈202 px`，`1.37× → 1.16×` 图标宽）。
- **竖屏影响**：`paddingRatio` 补丁不分方向。竖屏 `pdockicon = 58.5` 时单格 `74.95 dp`、`edgeSpacing = 8.23 dp`，8 图标 Dock 总宽 `616.1 dp`（可用 `614.3 dp`，`scale ≈ 0.997`，几乎 1:1）。
- **真机实测（`3008×1880`，桌面 `8.01.03.311`，`pid 29676`，2026-12-09 16:29）**：
  - 日志硬断言全过：`dart cfg cellw=131.00 cellpad=131.27 dp`、`dockh_scale: patched 6 sites (scale=1.5000)`、**`dockgap: patched 16 sites (ratio=0.5625 word=0x1e6c5001)`**、`dockradius: patched 0x1e66d001` 且**无** `dockedge: patched … -> 0x1e604066`、`ready … dockgap=16 dockhscale=6`，无 crash / tombstone，`miui_safe_mode=0`。
  - Flutter Dock 几何：`itemCount=12 itemSize=Size(74.3, 87.0) edgeSpacing=(8.2, 8.2, 0.0, 0.0)`，`bgBounds=98.7..949.8`（`851.1 dp` 宽 = `11 × 74.3` 图标 + `17.4` 分隔项 + `2 × 8.2` 两端留白）。

  | 测量项 | v1.6.5 实测 | v1.6.6 实测 | 目标 |
  |---|---|---|---|
  | Col 1 / Col 6 图标外边距 | `384 px` / `385 px`（`12.77% / 12.80%`） | **`478 px` / `478 px`（`15.89% / 15.89%`）** | `475–480 px` ✓ |
  | 左右对称误差 | `1 px` | **`0 px`** | `≤ 3 px` ✓ |
  | 图标水平净间距 | `240 px`（`1.39×`） | **`202–204 px`（均值 `202.8`，`1.17×`）** | `200–204 px` ✓ |
  | 图标上边距 | `164–166 px`（`8.78% H`） | `164–166 px`（`8.78% H`） | 未漂移 ✓ |
  | Dock 胶囊宽 | `2240 px`（`384..2624`） | **`2439 px`（`285..2724`）** | 增宽约 `9%` ✓ |
  | Dock 内相邻图标净间距 | `30–31 px`（无障碍 `29 px`） | **`47–49 px`（无障碍 `46–47 px`）** | `46–48 px` ✓ |
  | 末位图标右缘→玻璃边 | `≈664 px`（右侧全在动态区之后） | `≈47–49 px`（无障碍 `48 px`） | 约 `46–48 px` ✓ |
  | 胶囊高度 / 底边距 | `249 px` / `52 px` | `249 px` / `52 px` | `247 / 52 px` ✓ |
  | 槽位左缘→玻璃 | `29 px` | `22 px`（槽左 `307−285`） | `8.2 dp = 23.5 px` ✓ |

  > 注：Dock 右侧为「最近使用」动态区，条目数随使用变化（本次 11 图标 + 1 个 `50 px` 分隔项 = `itemCount 12`），像素测量取「8 个固定图标段内」的相邻净间距，以免跨分隔线的间隔污染统计。
- **竖屏回归（`1880×3008`，11 图标 + 1 分隔项）**：5×6 网格 30 图标正常、未受影响；Dock 全部 11 个图标完整、未裁切、未越界，胶囊左右留白均匀。但 11 个图标超出 `614.3 dp` 的 8 图标基准，Flutter 按 `ScaleDown` 压缩到 `itemSize=Size(53.8, 64.0)`（图标约 `42 dp ≈ 120 px`，v1.6.5 同时 11 图标约 `130 px`）。8 图标时才是设计目标 `616.1 dp`（`scale ≈ 0.997`，`≈ 58.5 dp` 不缩水）；如需在 11 图标下更接近 v1.6.5 的观感，可设 `debug.kpad.dockgap=0.53125`（横屏净间距回落至 `15.4 dp = 0.266×`，略窄于 iPadOS）。

### 28. Dock 同心胶囊圆角收敛与图标轮廓对比（v1.7.0，2026-12-09）

- **iPadOS 26 规范与实拍核查**：Apple Liquid Glass 中 `.glassEffect(in: .capsule)`（两端 `50%` 纯半圆）用于悬浮 Tab Bar / 工具栏；而 **iPadOS 26 主屏 Dock** 采用 **`ConcentricRectangle` 同心圆角**（外框圆角 = 内部图标圆角 + 内边距，实拍约占 Dock 高度 `35%–42%`，两端仍保留极短直边，而非 `50%` 纯药丸）。图标方面，iOS 26 较 iOS 18（`22.37%`）略微变圆至约 `25.89%–26.0%`（`60%` 连续曲率平滑）。
- **本机 HyperOS 4 图标圆角重测（`3008×1880`，Row 1 5 个纯背景统一蒙版图标，`174–175 px`）**：
  - 实测对角线 45° 内缩 `d45 = 13.85 px`（`7.94%`），整条拐角轮廓拟合连续曲率模型 **`R ≈ 26.5%`、平滑度 `~40%`**，平均误差仅 `0.18 px`（纯 G1 圆弧误差 `0.25 px`，整图拉梅超椭圆 `n ≈ 4.28`）。
  - 与 **iOS 26 Squircle（`R = 25.89%`、平滑度 `60%`）** 整条拐角平均误差仅 **`0.47 px`**（肉眼几乎无法分辨），无需改动系统图标蒙版。
- **HyperOS Dock 圆角公式与 `v1.7.0` 收敛**：
  - `dock_radius_va` 后 6 条指令实测计算 `dockRadius = (dockHeight - iconSize) / 2 + scale × baseIconRadius`（本机默认已自动加上 `verticalPad = 14.5 dp`）。
  - 因此默认 `debug.kpad.dockradius = 22.0 dp` 时，实际渲染圆角为 `14.5 + 22.0 = 36.5 dp`（占 `87 dp` Dock 高度的 **`42.0%`**），精确对齐 iPadOS 26 同心胶囊；若设为单条 `fmov` 上限 `30.0 dp`，实际得 `44.5 dp > 43.5 dp`，已直接钳位为 `50%` 纯半圆。
  - `v1.7.0` 移除 `v1.6.7` 中冗余的 16 字节 trampoline 分支，`dockradius` 收敛回 `22.0 dp` 默认值与单条 4 字节 `fmov d1` 补丁。

### 29. 桌面独立隐藏系统手势指示器（`EXTRA_FLAG_HIDE_NAV_BAR_VISUAL`，v2.5.6，2026-12-18）

- **框架与 SystemUI 原生通路**：
  - `android.view.MiuiWindowManager.LayoutParams.EXTRA_FLAG_HIDE_NAV_BAR_VISUAL = 0x2000`（`8192`）。
  - `miui-services.jar` 中 `DisplayPolicyStubImpl.getExtraNavigationBarAppearance(winCandidate, navColorWin)` 检查 `(winCandidate.mAttrs.extraFlags & 0x2000) != 0` 并置位 `appearance |= 0x1000`（`4096`），WMS 侧无额外权限拦截。
  - `MiuiSystemUI.apk` 中 `HomeHandleVisibilityController.onSystemBarAttributesChanged()` 监听 `(appearance & 0x1000) != 0`，调用 `updateHomeHandleTransparent(true)` 执行原生 Folme 渐隐（100 ms → `INVISIBLE`），切换至任意 App 时自动置 `false` 并渐显（200 ms → `VISIBLE`），且横竖屏旋转（`reEvaluate()`）、锁屏、下拉控制中心均由框架与 SystemUI 自动协调。
- **桌面侧零偏移硬编码注入**：
  - `com.miui.home` 通过 `/system_ext/lib64/libhyper_os_aidl.dylib.so` 的 `LayoutParams::write_to_parcel`（由 `BpWindowSession::addToDisplayAsUser` / `relayout` / `relayout2` 经 `serialize_option` 调用）向 WMS 提交窗口参数。
  - 通过 `dl_iterate_phdr` 动态解析 `libhyper_os_aidl.dylib.so` 的 `LayoutParams::write_to_parcel` 与 `libhyper_os_ui_public.so` 的未修饰 C ABI 辅助函数 `LayoutParams_get_type`、`LayoutParams_get_title`、`LayoutParams_add_extra_flags`（不硬编码结构体字段偏移）。
  - 在 `on_app_specialized` 同步挂钩（复用页克隆跳板 `dart_clone_hook`），仅当 `type == 1`（`TYPE_BASE_APPLICATION`）且窗口标题含 `"Launcher"` 时调用 `LayoutParams_add_extra_flags(lp, 0x2000)`（可通过 `debug.kpad.hidegesture=0` 关闭）。
- **隐藏手势条后的 Dock 位置与高度对齐（v2.5.6，2026-12-18，`3008×1880 @ 450dpi` / `1880×3008`）**：
  - 默认值调整为 `dockh=95.5 dp`（`dockicon=59.0 dp` 不变）、`pdockh=78.0 dp`（`pdockicon=58.0 dp`）；`install_dockheight_scale_patches()` 改为与 `install_dockgap_patches()` 同款的横竖屏分流跳板（`hc_dockh_scale_d1_entry` / `hc_dockh_scale_d2_entry`，按 `GridConfig` 列数区分 `6` 横屏 `95.5/59.0 ≈ 1.6186` 与 `4/5` 竖屏 `78.0/58.0 ≈ 1.3448`），不再受 `fmov` 立即数档位限制或单值撑高竖屏容器；`dockbottom=6.5 dp`、`pdockbottom=5.5 dp`；`dockradius=12.0 dp` 实得 `37.9 dp`（Dock 高的 `39.6%`，仍处于 iPadOS 26 同心圆角 `35%–42%` 范围）。
  - **横屏实测（`3008×1880`，`cellh=90.0 / cellshift=17.0 / dockh=95.5 / dockbottom=6.5`）**：Row 1 顶 `185–186 px`（`9.84%–9.89% H`，参考 `10.03% H`），Row 5 底 `1386–1387 px`（`73.72%–73.78% H`，参考 `73.95% H`），Col 1/6 外边距 `510 / 508 px`（`16.95% / 16.89% W`，参考 `16.89% / 16.80% W`），主屏/Dock 图标 `168–169 px`（`8.94%–8.99% H`）；Dock 玻璃 `y=1590..1858`（`84.57%..98.83% H`，总高 `269 px = 14.31% H`），底边距 `22 px`（`1.17% H`，参考 `1.05%–1.20% H`）。
  - **竖屏实测（`1880×3008`，`pcellw=95.5 / pcellpad=88.92 / piconsize=59.0 / pdockh=78.0 / pdockhmargin=18.0 / pdockminh=72.0 / pdockbottom=5.5`）**：Row 1 顶 `344 px`（`11.44% H`，参考 `11.52% H`），Row 6 底 `2319 px`（`77.09% H`，参考 `77.44%–77.54% H`），Col 1/5 外边距对称 `308 px`（`16.38% W`），图标 `168 px`（`8.94% W`）；Dock 玻璃 `y=2779..2983`（`92.39%..99.17% H`，高 `204 px = 6.78% H`，底边距从 `50 px` 降至 `25 px = 0.83% H`，对齐 iPadOS 26 参考 `0.68%–0.78% H`）；11 图标 + App 资源库按钮完整显示、无裁切。
  - **功能与回归**：`/data/user_de/0/com.miui.home/kpad_hyos.log` 命中 `dockhscale=6/25`、`pdock=5/11/0`、`dockgap=16/136`、`hidegesture=4/21`；横竖屏切换后 `com.miui.home`（PID 3956）稳定存活、无 crash。
- **页面指示器、Dock 饱满度、主屏图标与标签字号总对齐（v2.5.6 最终实测，2026-12-18）**：
  - **页面指示器定位与尺寸**：`Workspace._createIndicator` 读取的 `padIndicatorSpacing`（`indspace`）实为 `EdgeInsets.only(top: ...)`，将指示器从容器顶部下推，因此 `center_y = Dock_top - (indh - indspace)/2`。调整 `indspace=2.0 dp`、`lindh=47.5 dp`、`pindh=144.0 dp`、`dotsize=16.0 dp` 后，横屏圆点中心实测 `1522.0 px`（**`80.96% H`**，iPadOS 26 参考 `80.97% H`）、竖屏 `2567.0 px`（**`85.34% H`**，参考 `84.95% H`），单点垂直 FWHM `19 px`、中心距 `45.5–46.0 px`（参考 `~18.3–19.7 px` / `44.8 px`）。
  - **主屏网格、图标、Dock 与标签字号**：`iconsize=piconsize=60.0 dp`（横屏 `171–173 px = 9.10%–9.20% H`，竖屏 `170–171 px = 9.04% W`，圆角 `26%–28%`；横屏外边距 `16.89% / 16.86% W`、竖屏 `16.33% / 16.38% W`）；`dockicon=60.5 dp`、`dockgap=0.58`（横屏 Dock 图标 `173 px = 9.20% H`，上下留白 `48 px`，底边距 `22 px = 1.17% H`）；`pdockgap=0.48`、`pdockhmargin=15.0 dp`、`pdockbottom=4.5 dp`（竖屏 12 图标下 Dock 图标 `120 px = 6.38% W`、高 `201 px = 6.68% H`、底边距 `25 px = 0.83% H`，9 图标冷启 `162 px`、底边距 `19 px = 0.63% H`）；`labelsize=10.0 dp`（汉字实高 `26 px = 1.38% H` 横 / `27 px = 0.90% H` 竖，对齐参考 `1.35% H` / `0.88% H`）。
  - **真机验证（PID 24678）**：`kpad_hyos.log` 与 logcat 命中 `snap=2/2(60.00)`、`dockhscale=6/9`、`dockgap=16/76`、`labelsz=10.00(38/38)`、`dotsize=4`、`ind=1`、`hidegesture=6/14`。
- **编译优化与 HyperQuartz 全家桶联动加强（v2.5.6，PID 28817）**：
  - `tools/build.sh` 升级至 Full LTO（`-flto -Wl,--lto-O3 -Wl,-O2`）、`-fomit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables -fmerge-all-constants`、`-Wl,--pack-dyn-relocs=android -Wl,-z,relro,-z,now -Wl,--build-id=none` 及 `--remove-section=.comment`，`libkpad_hyos.so` 从 `200,216 B` 降至 **`190,648 B`**（`-4.8%`），`tools/package.sh` 使用 `compresslevel=9` 打出 **`195,569 B`** 模块包，`dart census` 冷启命中缓存耗时 `5.20 ms`。
  - `post-fs-data.sh` 与 `on_app_specialized` 统一支持 `debug/persist.kpad.suite.en` 与 `debug/persist.kpad.grid.en` 开关，广播 `debug.kpad.suite.grid` 及 `debug.kpad.grid.{layout,dock_radius,dock_h,pdock_h,dock_bottom,pdock_bottom,hidegesture}` 完整联动契约，并记录全部 4 个同系模块版本（`fonts=v2.4.1[1] glass=v2.6.1 sb=v2.5.1 wp=v2.1.0`）。
