# 宿主集成注意事项

> 状态: 有效 · 上次核对: 2026-10-30 · 权威源: `src/avox_apple/IOSHelper.mm`、
> `src/avox/module/ModuleMgr.cpp`、`src/avox_vulkan/VkContext.cpp`、`src/avox_vulkan/vulkan/VkShader.cpp`、
> `src/avox_freetype/FontMap.cpp`、`src/avox/Avox.cpp`

给「把 avox 当引擎嵌进产品」的项目看（panvox、avoxkit 这一类）。平台覆盖
Windows / macOS / iOS / Android / Linux。

**一句话**：avox 的加载全靠「按约定目录名去找」——资源、插件、模型、字体、CA、
Vulkan loader 各有固定解析规则；**路径不对时绝大多数是静默降级**：不崩、不报错，
只是功能没效果。所以集成验收不能凭「跑起来了」，要按本文的判据逐项核。

---

## 1. 随包资源（第一条必看）

### 1.1 各平台落地位置

| 平台 | 落位 | 代码路径 |
|---|---|---|
| Windows | `<avox.dll 所在目录>/assets/{glsl,fonts,images,models,certs}`（未加载 dll 时退 exe 目录） | `getAvoxPath() + "/assets/"` |
| Linux | `<可执行文件目录>/assets/…` | 同上 |
| Android | APK 内 `assets/{glsl,fonts,…}`（AAssetManager，不需落盘） | `loadShader(assetManager, path)` |
| **macOS** | `<App>/Contents/Resources/avox.bundle/{glsl,fonts,…}`（整包）或 `<App>/Contents/Resources/{glsl,fonts,…}`（扁平） | `getShaderPath()` → `getBundlePath("avox.bundle", …)` |
| **iOS** | `<App>/avox.bundle/…`；App Store 包必须改名 `avox_res/…` | 同上，查不到自动试 `avox_res` |

**Apple 不认 `assets/` 前缀，但认两种落位：整包 `avox.bundle/`，或直接扁平
`Resources/<子目录>/`。** 这是最容易踩的一条：`assets/` 是 Windows/Linux
分支的约定（那条走 `getAvoxPath() + "/assets/"`），而 `__APPLE__` 分支压根
不调 `getAvoxPath()`（`VkShader.cpp` 的 `#elif __APPLE__`），它只走
`getBundlePathIn`（`IOSHelper.mm`），查找链只有四条：

1. `mainBundle` 里能枚举到的 `avox.bundle`（`NSBundle pathForResource:`）
2. `Contents/Resources/avox.bundle/<相对路径>`
3. `Contents/Resources/<相对路径>`（例：直接摆成 `Resources/glsl/*.spv` 也认）
4. 当前工作目录下的同名结构

外加一条 iOS 专有分支：`Frameworks/<pod>.framework/avox.bundle/…`（CocoaPods
`use_frameworks` 会把 pod 资源塞进框架目录，`mainBundle` 永远找不到）。

> 2026-10-30 实证（avoxkit 录屏全绿）：把 243 个 `.spv` 摆到
> `Contents/Resources/assets/glsl/` 再软链 `Contents/MacOS/assets`——按 Windows
> 的思路很合理，但 Apple 上一个文件都没命中。4 个 compute 层
> （`rgba2yuvV1`/`resize`/`yuv2rgbaV1`/`scene`）被静默禁用，采集写出的视频轨
> 每帧全是 YUV(0,0,0)，在播放器里显示为**深绿**；音轨正常，极易误判成播放器
> 或缩略图问题。同天改摆扁平 `Resources/glsl/` 后复测：19.27s 实录
> `YAVG≈50.3`（修复前恒 0），管线
> `VkInputLayer(rgba8) → VkRGBA2YUVLayer(r8) → VkOutputLayer(r8)`。

### 1.2 为什么失败是静默的

- 着色器加载失败走 `LOGASSERT`，release 下被编掉，只剩 `VkLayer.cpp` 一行
  `glsl module null, layer disabled` 的 warn；层被禁用后管线不写输出表面，
  下游拿到的就是全零帧。
- 字体缺失退默认字体；模型缺失报「未下载」；图片缺失退按钮态。

**所以宿主必须做两件事**：把一键加载日志接到自己这边（§3.4），验收时看像素
/看能力位，而不是看「进程还活着」。

### 1.3 判据

```bash
# 资源是否命中（Apple 举例：应能列出 *.spv）
find "$APP/Contents/Resources" -maxdepth 3 -name "*.spv" | head -3
# 加载失败
grep -E "load shader failed|layer disabled|Failed to load font" <宿主日志>
# 视频轨是否真有像素：YAVG/UAVG/VAVG 恒 0 = 空帧
ffmpeg -i out.mkv -vf signalstats,metadata=print -f null - 2>&1 | grep -E "YAVG|UAVG|VAVG"
```

---

## 2. 动态库、插件与符号

### 2.1 插件放哪

`ModuleMgr::getAvoxPluginsDir()`：

| 平台 | 目录 |
|---|---|
| Windows | `getAvoxDllDir() + "\\plugins"` |
| macOS / iOS / Linux | `getAvoxDllDir() + "/plugins"` |
| Android | 与 `libavox.so` 同目录**平铺**（`nativeLibraryDir`，无 plugins 子目录） |

`getAvoxDllDir()` 对非 Windows 是 `dladdr(avoxModuleMarker)`——**定位到的是
avox 符号实际所在的那张二进制**。avox 以静态库形态链进宿主 shim 时，结果就是
**shim 的目录**（不是 exe、也不是 .a 的位置）。宿主要换目录，用
`ModuleMgr::Get().setPluginsDir(dir)`，且必须在启动扫描之前调。

插件 `.dylib` 依赖的运行时库（如 `libonnxruntime.*.dylib`）按 `@loader_path`
找，与插件同目录即可。

### 2.2 符号可见性（Apple/Linux 上最容易卡住）

插件以 `dlopen(path, RTLD_NOW | RTLD_LOCAL)` 载入，而插件自己是
`-undefined dynamic_lookup` 编的——它的 `avox::*` 未定义符号**只能从进程全局
符号表解析**。所以宿主必须让 avox 符号进全局表：

- **macOS / iOS**：`dlopen("<shim>.dylib", RTLD_NOW | RTLD_GLOBAL)`（avoxkit
  `macos/Runner/MainFlutterWindow.swift` 实证），别用 `RTLD_LOCAL`。
- **Linux**：`-rdynamic`（或 `--export-dynamic`）链可执行文件。
- **Windows**：不受影响，插件走导入库 / `GetProcAddress`。

判据：`nm -gU <shim>.dylib | grep -i AvoxManager` 有输出；插件缺失时的特征
是「插件全缺 / `image_inpaint=0`」，而不是崩。

### 2.3 别让 strip 削掉符号

iOS 归档出包默认会 strip **主执行文件**的全局符号（连导出表一起），
`DynamicLibrary.process()` 一类的符号查找会全空——panvox TestFlight
1.0.0(2) 实证：引擎桥全部失联，浏览/界面正常，播放全断。

对策：**引擎+shim 出 framework / dylib 形态**，宿主按绝对路径 `dlopen`，
不要指望主执行文件导出符号。出包后自查：
`nm -gU <可执行文件>` 与 `nm -gU <shim>.dylib` 对比导出数。

### 2.4 Vulkan loader

`VkReg` 静态初始化时 `volkInitialize()`：非 Apple 按名找 `libvulkan.so.1`；
Apple 上 volk 依次 `dlopen("libvulkan.dylib")`、`dlopen("libvulkan.1.dylib")`
——所以把 MoltenVK 改名 `libvulkan.1.dylib` 摆到 shim 同目录（rpath 命中）。
iOS 真机另有显式分支：先 `dlopen("@rpath/MoltenVK.framework/MoltenVK")`，
再退 `RTLD_DEFAULT`（静态链入时）。

拿不到 loader 的后果是**能力降级不是崩溃**：`caps.vulkan=false`，缩放转码报
`output_finalize_failed`、抓帧报 `render_unavailable`，预览退软件路径。

### 2.5 运行库自查

```bash
otool -L <shim>.dylib          # @rpath/@loader_path 是否都能解
otool -L plugins/*.dylib       # 插件对 onnxruntime 等的引用
codesign -v <App>              # 换机后先过这一关
```

---

## 3. 运行期注入

### 3.1 模型

模型**不随包**是既定口径：宿主启动时把可写根注入进来，
`avox::setModelsRoot(dir)`（C ABI: 各产品 shim 的 `*_set_models_root`）。
`getModelFilePath(name)` 先查该根、缺文件再回落包内 `models/`。产品侧自己负责
下载与 sha256 校验。

### 3.2 字体

`FontMap` 的解析顺序（`src/avox_freetype/FontMap.cpp`）：

| 平台 | 顺序 |
|---|---|
| Android | APK `assets/fonts/<name>` |
| iOS | `avox.bundle/fonts/<name>`（只有这一条，拿不到就退默认字） |
| macOS | `avox.bundle/fonts/<name>` → `/System/Library/Fonts/<name>` |
| Windows | `<exe>/assets/fonts/<name>` |

**CJK 字幕必须随包喂字体**：iOS 沙盒打不开系统私有 PingFang（
`/System/Library/...` 下的 `.ttc` 打不开），缺包内字体时表现为「整行方框
（tofu），方框数 = 字符数」。Mac 上看似能用是因为有系统目录兜底，别拿它当验证。

### 3.3 CA 证书

包内 `certs/cacert.pem` 是 TLS 根（iOS/Android 没有可用的系统 CA 兜底）。
Android 另需把 certs 目录喂给 ffmpeg（`IOParseFF` 里按
`assets/certs/cacert.pem` 优先解析，再退系统目录）。缺这份文件的表现是
HTTPS 直链/Agent 请求握手失败，而本地文件播放正常。

### 3.4 日志

宿主必须接一个 observer，否则「加载失败」这类 warn 全丢：

```cpp
avox::setLogAction([](int32_t level, const char* msg){ /* 写自己的日志 */ });
// 或实现 ILogOb：setLogObserver(&ob) / restoreLogObserver()
avox::flushLog();   // 取缓冲前同步排空（宿主日志是异步的）
```

### 3.5 生命周期

- **iOS**：引擎内 `AppLifecycleObserver` 在 `WillResignActive` 停管线（后台
  GPU/硬解不可用），回到前台由宿主重新起播。
- **macOS**：不注册——失焦不是挂起，窗口不可见时渲染侧自己跳帧。
- **退出**：**必须先收尾再让进程退**。引擎线程还在跑而宿主已析构互斥量/FFI
  回调，会在退出期必崩（mac 播放中退出实测定谳）。收尾顺序（panvox
  `native/shim/pvx_forward.inc` 的 `pvx_shutdown_common` 是可直接照抄的模板）：

  1. 摘掉所有推到宿主的回调（Dart/Flutter 的 NativeCallable 随 VM 关闭失效，
     引擎线程再回调即跳空）；
  2. 断掉常驻会话（如 remote/SMB 通道）；
  3. 逐个播放器：停纹理桥线程 → 摘 render/state observer → `close()`；
  4. 平台尾段 `avox::AvoxManager::clean()`。

  这个函数必须可重入（Flutter 两段式 terminate 会调多次）。

---

## 4. 打包、签名与商店

### 4.1 iOS App Store（90035 三连拒，都踩过）

| 规则 | 现象 | 做法 |
|---|---|---|
| `*.bundle` 后缀目录按「嵌套代码」要求独立签名 | 本地 `codesign` 全绿，服务器 90035 拒 | 改名 `avox_res`（引擎 `getBundlePath` 按名兜底） |
| 资源里的脚本类文件（`.py/.mm/.m/.sh/.rb/.pl`）逐文件点名 | 同上，无 shebang、无执行位也判 | 入包前删掉（iOS 上是死重） |
| 非 ASCII 文件名 | 服务器端封条校验逐文件漂移点名，本地复现不出 | 按字节筛掉 |

模型不随包（走 §3.1 下载），否则体积与校验都受牵连。

### 4.2 macOS 代码门禁

- **二进制/资源必须在 xcodebuild 之内写入并签名**（Podfile `script_phase`），
  构建完之后再 `cp` 进去会被门禁拒绝加载（`dlopen` 报 ENOENT），事后重签无效。
- **ad-hoc 与 hardened runtime 互斥**：自签（`-`）包不要加
  `--options runtime`，否则库校验报 `different Team IDs` 启动即崩；走
  Developer ID 公证时才开。
- **签名身份要固定**：ad-hoc 的 cdhash 每次重建都变，导致 TCC 授权（屏幕录制、
  本地网络）失效但设置里开关还是开的——用固定自签证书（panvox/avoxkit 用
  `panvox-dev`），或 `tccutil reset` 后重新授权。
- 构建相位里**别 `rm -rf` 大目录**：本机批量删除保护（>50 文件）会拦下子进程，
  让 `script_phase` 在编译通过之后整体失败。用 `ditto` 原地覆盖合并。

### 4.3 沙盒 entitlements 清单

| key | 什么时候要 |
|---|---|
| `files.user-selected.read-write` | 用户选目录/文件（其余路径一律不可写） |
| `network.client` | 直链播放、模型下载 |
| `network.server` | 引擎侧监听（tsnet/magicsock 绑 UDP） |
| `NSLocalNetworkUsageDescription` | 局域网 NAS/WebDAV 发现与连接（macOS 隐私门） |

---

## 5. 自查清单（集成完成前逐项过）

```bash
APP=<你的 .app / 安装根>

# 1) 资源
find "$APP/Contents/Resources/avox.bundle" -maxdepth 1     # Apple
ls "$APP/assets/glsl" | head -3                            # Windows/Linux

# 2) 插件与 loader
ls "$APP/Contents/Frameworks/plugins" 2>/dev/null || ls "$APP/plugins"

# 3) 符号
nm -gU "$APP/Contents/Frameworks/<shim>.dylib" | grep -ci avox

# 4) 签名
codesign -v "$APP" && otool -L "$APP/Contents/Frameworks/<shim>.dylib" | head

# 5) 像素（转码/录屏/导出类功能必做）
ffmpeg -i <产物> -vf signalstats,metadata=print -f null - 2>&1 | grep YAVG
```

日志侧再确认三条**没有**：`load shader failed`、`layer disabled`、
`Failed to load font`。

---

## 6. 静默失败速查

| 症状 | 根因 | 修法 |
|---|---|---|
| 转码/录屏/导出全黑或**深绿**，音轨正常 | 资源没命中 → compute 层被禁用 → 视频轨全 0 | §1，摆到 `avox.bundle`/`assets`（按平台） |
| 预览/场景层不出图，导出只剩背景 | 同上（`scene.comp.spv` 没加载） | §1 |
| 缩放转码 `output_finalize_failed`、抓帧 `render_unavailable` | 没有 Vulkan loader | MoltenVK 改名 `libvulkan.1.dylib` 与 shim 同目录（§2.4） |
| 插件全缺、`image_inpaint=0` | 宿主 RTLD_LOCAL 载入，插件解析不到 avox 符号 | §2.2 |
| 播放/字幕/桥接全断，界面正常 | 主执行文件被 strip，导出表被削光 | 出 framework/dylib 形态（§2.3） |
| 字幕整行方框 | 缺包内 CJK 字体（iOS 无系统兜底） | §3.2 |
| HTTPS 直链/Agent 握手失败，本地文件正常 | 缺 `certs/cacert.pem` | §3.3 |
| 退出必崩 | 引擎线程活过宿主析构 | §3.5 收尾顺序 |
| 录屏/本地网络授权「开了但没用」 | ad-hoc cdhash 变了 | 固定自签证书（§4.2） |
| `script_phase` 编译后整体失败 | 相位里 `rm -rf` 被批量删除保护拦 | 改 `ditto`（§4.2） |

---

## 7. 参考实现

- **panvox**（在售，最全）
  - `tools/deploy_macos_runtime.sh` §3b：`avox.bundle` → `Contents/Resources/`
  - `tools/deploy_ios_runtime.sh`：`avox_res` 改名 + 脚本类/非 ASCII 名剥离
  - `app/macos/Podfile`：`script_phase` 内拷入并签名
  - `native/shim/pvx_forward.inc`：`pvx_shutdown_common` 收尾模板
- **avoxkit**（新仓，文档化最细）
  - `script/build_macos.sh`：出包装配
  - `macos/Runner/MainFlutterWindow.swift`：`dlopen(… RTLD_GLOBAL)`
  - `docs/macos-porting.md` §4.5（坑位表）/ §9.3（2026-10-30 绿帧复盘）
- panvox 出包口径：`panvox/docs/avox-build-and-deploy.md` §3.7

> 两个参考仓与本仓是兄弟目录；路径按各自仓库根书写。
