# 第 17 课 · Android 原生 JNI App：把同一个 C 核心搬进手机
> 分类：跨平台代码

> 模块：`android/`（Gradle + NDK）、`src/utils/plat.{c,h}` 的 `__ANDROID__` 分支
> 配套：**`android/` 真实工程本身**——本机 ARM64 Linux 已实测编出 `libskedaddle.so`（1.86 MB）
> 与 `app-debug.apk`（11.4 MB）；本课是**第一门不配 `tutorial/NN_xxx` 小程序**的课，因为
> 它要跑的正是产品工程，而不是一个自包含玩具。构建/部署/自托管命令见 [`../android.md`](../android.md)，
> 本课只讲「为什么这么设计」。
> 前置：第 15 课平台抽象层（尤其 3.5 Android 分支）、第 7 课渲染管线（`app_render_to_buf`）、
> 第 16 课 Qt 前端（alpha 教训）、第 11 课分层门禁。

## ① 教学目的

桌面端的 `ui_qt` 用的是 Qt，Android 没有 Qt 运行时，也没有 X11/Wayland。一个自然的坏做法是
「给 Android 重写一套渲染 + 算路」——那会立刻产生第二份地图逻辑，从此两边行为分叉。
本工程选的是另一条路：**C 核心一行不改，只换壳**。学完本课应能说清三件事：

1. **边界在哪**：Java 与 C 之间只有一个类（`Skedaddle`，13 个 `native` 方法）和一个文件
   （`skedaddle_jni.cpp`，13 个 `JNIEXPORT`）；核心仍走第 7 课已经暴露好的 `app_*` 缓冲渲染 API。
2. **平台差异怎么进来的**：Android 没有 `$HOME` / `XDG` / `TMP`，也没有「可执行文件」，
   全部靠 JNI 在 `app_init` **之前**注入目录（第 15 课 3.5）。顺序错了，症状不是崩溃，而是
   「有图无线无字」——静默失败最难查。
3. **为什么不破坏分层**：`android/` 是 `ui_qt` 的**同级替代前端**，不是新的一层；
   `utils ← pbf ← map ← route ← render ← ui` 这条 DAG 一个箭头都没改。

## ② 功能构成

| 文件 / 类 | 职责 | 关键位置 |
|---|---|---|
| `java/.../Skedaddle.java` | 唯一的 native 门面；`static { System.loadLibrary("skedaddle"); }` | `Skedaddle.java:10-75`（声明 30-74） |
| `cpp/skedaddle_jni.cpp` | JNI 桥：13 个 `Java_com_skedaddle_android_Skedaddle_*` 函数，持有全局 `App g_app` + `SkMutex` | `skedaddle_jni.cpp:32-259` |
| `java/.../MapView.java` | `SurfaceView` + 30 fps 渲染线程 + 平移/双指缩放/双击/点选反投影 | `MapView.java:27,179-205` |
| `java/.../MainActivity.java` | 抽 `assets/fonts/` 字体到 files 目录、搜索面板、导航按钮 | `MainActivity.java:42,82-90,276` |
| `cpp/CMakeLists.txt` | 复用仓库 `src/` 全部核心源码：`skedaddle_core STATIC` → `skedaddle SHARED` | `CMakeLists.txt:114-127` |
| `src/utils/plat.c` | Android 目录注入 + TTS/exe/temp/config/font 平台分支 | `plat.c:1205-1244`（详见第 15 课 3.5） |
| `java/.../Prefs.java` | `SharedPreferences` 配置中枢：服务器地址 / 自动更新开关 / 每日检查时间戳 / 三个显示开关统一存取 | `Prefs.java:13-75`（键名 16-21） |
| `java/.../Downloader.java` | HTTP 下载（M2 起带整包 sha256 校验，2026-11-16 再加实收字节数校验）+ zip 解包（地图包与 APK 共用） | `Downloader.java:22,36,45,62,149` |
| `java/.../Manifests.java` | 解析省图 / App 清单（M2 起含 `sha256`、`chunksUrl`、`chunks.json`） | `Manifests.java:21,24,45,89,126` |
| `java/.../ChunkDelta.java` + `ChunkUpdater.java` | 4 KiB 块差分：plan / HTTP Range / 按偏移重组 / 整包哈希提交 | `ChunkDelta.java:25,91,107,164`；`ChunkUpdater.java:28,52` |
| `java/.../AtomicCommit.java` | 落盘提交的唯一入口：`rename(2)` 原子替换 + 先 fsync 数据、后 fsync 目录 | `AtomicCommit.java:46,55` |
| `java/.../DownloadActivity.java` | 地图增量更新：`.skversion` 比对、哈希校验、差分优先回落整包、本地 zip 安装 | `DownloadActivity.java:42,49,181,197,299` |
| `scripts/gen_chunks.py` + `scripts/java_gate.sh` | 块表生成/离线校验 + 主机 Java 编译与夹具门禁 | 见 `docs/android.md` §11.1.1–11.1.2 |
| `java/.../UpdateChecker.java` + `SettingsActivity.java` | App OTA：比 `versionCode` → 下 APK → `FileProvider` 调系统安装器 | `UpdateChecker.java:33,43,52`；`SettingsActivity.java:25,76` |
| `AndroidManifest.xml` | `INTERNET`、`REQUEST_INSTALL_PACKAGES`、`FileProvider` | `AndroidManifest.xml:5,8,44-52` |

## ③ 怎么实现（核心教学点）

### 3.1 一条边界：13 对 13

Java 侧只声明，不做任何地图逻辑：

```java
// Skedaddle.java:30-35（节选）
public static native boolean init(String graphDir, String filesDir, String cacheDir,
                                  String fontDir, int w, int h, String fontPath, int fontSize);
public static native void render(int[] pixels, int w, int h);
```

C++ 侧的每个函数都由**包名 + 类名 + 方法名**机械决定：
`Java_com_skedaddle_android_Skedaddle_init` ↔ `Skedaddle.init(...)`。
所以改包名 / 类名必须同步改 `skedaddle_jni.cpp` 里全部函数前缀，否则运行时抛
`UnsatisfiedLinkError`（编译期一个错都不会报）。这是 JNI 最典型的「拼写即契约」。

> **练习**：在 `Skedaddle.java` 里加一个 `native int nodeCount()`，按同样规则在
> `skedaddle_jni.cpp` 补上 `Java_..._nodeCount`，让它返回 `g_app` 里的节点数 ——
> 体会「加一个 API 只动这两个文件，核心源码零改动」。

### 3.2 `init` 的顺序：注入目录必须早于 `app_init`

```cpp
// skedaddle_jni.cpp:51-57（节选）
sk_android_set_paths(fdir, cdir);              // ① files/cache 先注入
if (fodir) sk_android_set_font_dir(fodir);    // ② 字体目录
memset(&g_app, 0, sizeof(g_app));
if (!g_mu) g_mu = sk_mutex_create();
int rc = app_init(&g_app, gdir ? gdir : "", (int)w, (int)h, fp, fs, nullptr);  // ③ 才初始化
```

调用链是 `MainActivity`（`MainActivity.java:82-90` 取 `getFilesDir()` / `getCacheDir()`、
`276` 抽字体）→ `MapView.java:116` 的 `Skedaddle.init(...)` → 上面这段。
**为什么顺序是硬约束**：`app_init` 内部会读配置目录、建字体，`plat.c` 的
`sk_config_dir` / `get_font_dir` 在 Android 上唯一的数据来源就是这两个全局量；
注入晚了，`get_font_dir` 会静默失败 ⇒ `font_open_default()` 返回 NULL ⇒
`paint_frame` 的 `if(a->font)` 把文字全丢掉。第 16 课记过这条门控，这里就是它的触发路径。

#### 3.2.1 `init` 失败时：检测 → 引导下载 → 自动重载

把失败只写进 Log 是不够的：用户看到的是一块永远写着「正在加载图集…」的黑屏，
既不知道原因，也找不到入口。`app_init → mapset_load` 在 `graphDir` 不存在、
或没有含 `manifest.txt` 的省目录时返回 -1（第 4 课），JNI `init` 于是返回 false。
现在这个结果被接成一条**可操作的路径**：

| 环节 | 落点 |
|---|---|
| 检测 | `MapView.java:109-136`：`surfaceChanged` 把 init 结果经 `OnInitListener` 用 `post(...)` 切回主线程 |
| 引导 | `MainActivity.java:331-353` 弹「未检测到地图数据」：下载省图 / 设置服务器 / 稍后 |
| 重载 | 从下载页返回 `MainActivity.java:299-307`（`onResume`）调 `MapView.retryInit()`，成功后不必杀进程重启 |

```java
// MapView.java:143-158（retryInit 完整实现，逐字）
    public void retryInit() {
        if (!mPrepared) return;
        mHint = getResources().getString(R.string.map_hint_loading);
        new Thread(() -> {
            boolean ok;
            synchronized (mInitLock) {
                if (mW <= 0 || mH <= 0) { notifyInit(false); return; }
                ok = Skedaddle.init(mGraphDir, mFilesDir, mCacheDir,
                        mFontDir, mW, mH, mFontPath, mFontSize);
                mInited = ok;
                mHint = ok ? null : getResources().getString(R.string.map_hint_missing);
                Log.i(TAG, ok ? "native init retry OK" : "native init retry FAILED");
            }
            notifyInit(ok);
        }, "skedaddle-init-retry").start();
    }
```

画布也不再永远写「正在加载图集…」：`drawInitializing`（`MapView.java:208-217`）读
`mHint`，由 `prepare` 置为加载中，init 失败后改成「未检测到地图数据 · 请点『下载』获取省图」。

两个容易忽略的点：

- **回调必须切主线程**：`surfaceChanged` 在 `mInitLock` 内，通知只投递 Runnable，
  不在锁里碰 UI（`MapView.java:132-136`）。
- **重载要放后台线程**：337MB 级图集放主线程会 ANR；`retryInit` 与渲染线程共用
  同一把 `mInitLock`，保证不与 `render()` 并发访问进程级 `g_app`。JNI `init` 在
  `g_inited` 为真时先 `app_shutdown`，所以重复调用是安全的。

> **边界：只检测 + 引导，不自动下载。** 默认 `server_base` 为空，没有服务器就无从
> 下载；对话框因此同时给「设置服务器」和「下载省图」两个入口，后者在无服务器时还能
> 走「从本地文件安装」选 zip。另外运行中 `adb push` 热推进来的图集**仍需重启应用**
> （C 核心只在 init 时扫一次 graph 根），而应用内安装完返回会自动重试——这是两条
> 路径的区别。

### 3.3 每帧：30 fps 渲染线程 + 强制不透明

```java
// MapView.java:189-204（节选，RenderThread.run）
c = holder.lockCanvas();
if (c != null) {
    synchronized (mInitLock) {
        if (mInited && mPixels != null && mBitmap != null) {
            Skedaddle.render(mPixels, mW, mH);
            mBitmap.setPixels(mPixels, 0, mW, 0, 0, mW, mH);
            c.drawBitmap(mBitmap, 0, 0, null);
        }
    }
}
...
if (c != null) holder.unlockCanvasAndPost(c);
Thread.sleep(FRAME_MS);   // FRAME_MS = 33 → ~30fps
```

JNI 的 `render`（`skedaddle_jni.cpp:82-110`）同步视口尺寸、收割后台算路结果，然后调
`app_render_to_buf` 直接写进 Java 的 `int[]`。**关键的一行在 C++ 侧**：

```cpp
/* skedaddle_jni.cpp:105-107（节选，略去中间的注释行）*/
long n = (long)w * (long)h;
for (long i = 0; i < n; i++) p[i] |= 0xFF000000u;
```

C 软件光栅 `raster_rgb` 只写 RGB，缓冲恒为 `0x00RRGGBB`；`Bitmap` 按 ARGB_8888 上传时
alpha=0 ⇒ **整屏全透明花屏**。这与第 16 课 Wayland 下 `map_canvas::renderNow` 必须
`OR 0xFF000000` 是同一个坑，只是从 `QImage` 换成了 `Bitmap`。凡是把 `app_render_to_buf`
接到新的显示后端，这一行都是必带项。

### 3.4 CMake：整核心进 STATIC，只把 JNI 桥做成 SHARED

```cmake
# android/app/src/main/cpp/CMakeLists.txt:114-127（节选）
add_library(skedaddle_core STATIC
  ${PBF_SRCS} ${MAP_SRCS} ${ROUTE_SRCS} ${SEARCH_SRCS} ${RENDER_SRCS}
  ${UI_SRCS} ${UTILS_SRCS} ${EXTRA_TP})
target_link_libraries(skedaddle_core PUBLIC log z m)

add_library(skedaddle SHARED skedaddle_jni.cpp)
target_link_libraries(skedaddle PRIVATE skedaddle_core log)
```

`SK_SRC` 指向仓库根（`CMakeLists.txt:4`，从 cpp 目录向上 5 级），所以**核心源码只有一份**，
Android 工程里没有任何 `src/` 的拷贝。编成单个 STATIC 再链进 SHARED，是为了避开桌面端
多库链接顺序问题（第 11 课记过 `-Wl,--start-group` 被移除的历史）。

> **宿主判据别写成 `WIN32`**（`CMakeLists.txt:19-42`）：protobuf-c 绑定由 host 工具
> 生成，而 Android 是交叉编译——CMake 的 `WIN32` 描述的是 **target**（这里是
> Android，恒为 false），判断宿主必须用 `CMAKE_HOST_WIN32`。Windows/MSYS2 的
> `protoc-c.exe` 其实是 `protoc-gen-c` 插件二进制（与 `protoc-gen-c.exe` 同一份
> 文件），不认 `--c_out`，所以走 `protoc --plugin=protoc-gen-c=... --c_out=`；
> Linux 才用独立 `protoc-c`。桌面 `CMakeLists.txt` 的 `if(WIN32)` 能成立，只因
> 它的 target 就是 Windows。判据写错的表现很隐蔽：CMake 配置不报错，直到 ninja
> 执行生成命令才抛 `Unknown option: --c_out`。

> **第三方必须 vendor**：NDK 不自带 `sqlite3` 与 `protobuf-c` 运行时，缺了会直接链接失败
> （`CMakeLists.txt:56-80` 有 WARNING）。`android/scripts/vendor-thirdparty.sh` 负责取源，
> `thirdparty/` 被 `.gitignore` 排除——**克隆后不跑这个脚本必失败**。
> 这也是「构建」与「教程」分工的原因：命令在 `docs/android.md` §4，本课只讲依赖为什么存在。

### 3.5 增量更新 / OTA：两种清单，一条 `Downloader`

| | 地图数据 | App 自身 |
|---|---|---|
| 入口 | `DownloadActivity.java:42` | `SettingsActivity.java:76` → `UpdateChecker.java:33` |
| 清单 | `<serverBase>/map/manifest.json`（`Manifests.java:45`） | `<serverBase>/app/update.json`（`Manifests.java:126`） |
| 版本判据 | 省目录里的 `.skversion` 文件（`DownloadActivity.java:49`） | `versionCode`（当前 `build.gradle:28` = 1） |
| 落盘 | 解包到 `graph/<id>/` 并写 `.skversion`（`DownloadActivity.java:299`） | 下 APK 到 `updates/`，经 `FileProvider` 调系统安装器（`UpdateChecker.java:52`） |
| 权限 | `INTERNET` | `REQUEST_INSTALL_PACKAGES`（`AndroidManifest.xml:8`） |

两者共用 `Downloader.download` / `downloadVerified` + `Downloader.extractZip`
（`Downloader.java:36,45,100`）。

**M2 补记（2026-11-12）**：省图清单多了 `sha256`（zip 整包哈希）、`chunksUrl`、
`chunkSize` 三个可选字段 —— 缺了照样能解析，只是「未校验 / 走整包」，这是老服务端的
兼容路径，不能用「能解析」当「校验生效」的证据。有 `chunksUrl` 时走
`ChunkUpdater.update()`：拉远端 `chunks.json` → 与本地块表逐块比对 → 只对变化块发
`Range` → 重组后整包 sha256 通过才提交，失败保留旧图并回落整包。判据由
`scripts/java_gate.sh` 在主机用 JDK 17 实跑（改 1 块只传 4096 B、全等传 0 B、
写错一块被拒）；★ 真机下载链路仍未验证，格式细节见 `docs/android.md` §11.1。

**M2 补记二（2026-11-16）：提交不是原子的 —— 四处「先删后改」**

差分算得再准，最后落盘那两步仍可能把用户的地图拆了。四处提交点原来都是同一个
写法（`ChunkUpdater` 的数据文件与块表、`ChunkDelta.apply` 的 `.new` 与
`verifyAndCommit` 的整包）：

```java
if (dest.exists() && !dest.delete()) throw new IOException("无法覆盖 " + dest);
if (!tmp.renameTo(dest))             throw new IOException("rename failed: " + dest);
```

两步之间进程被杀（Android 上很常见：低内存 LMK、用户「强行停止」、OTA 重启），
目录里就只剩 `xxx.new` 而没有正式的 `xxx`——**地图省整个消失**，而 `chunks.json`
还是旧的，下次更新按旧块表去 patch 一个不存在的文件，只能回落整包重下。

关键认识：这个窗口**不可能靠"小心点"消除**，它由两次系统调用之间的任意时刻决定；
而 POSIX 的 `rename(2)` 本身就能覆盖已存在的目标且原子——目录项要么指旧 inode、
要么指新 inode，没有"没有"这个中间态。所以"先删"这步纯属自找。

| 位置 | 修法 |
|---|---|
| `AtomicCommit.commit(tmp, dest)` | **先查 `tmp.isFile()`**（临时文件没了就不许动 dest）→ `syncFile(tmp)` → `Files.move(REPLACE_EXISTING, ATOMIC_MOVE)` → `syncDir(parent)` |
| `ChunkDelta.apply` / `verifyAndCommit` | 尾部两步合并成一次 `AtomicCommit.commit` |
| `ChunkUpdater.update` | 数据文件逐个原子替换，**块表最后**提交（它一更新就等于宣称数据都是新版了） |
| `ChunkUpdater.cleanStaleTemps` | 进来先清上次被杀留下的 `.new` / `.new.part` / `chunks.json.new`（从不被接管，白占几百 MB） |
| `ChunkUpdater.readAll`（2026-11-17） | 读清单改**流式**：不再 `new byte[(int) f.length()]`——清单异常放大（>2GB int 截断）或读期间被并发改短时不 OOM、不越界，最多浪费一个 16 KiB 缓冲 |

两个容易漏的细节：**先 fsync 再 rename**（rename 只改目录项，数据还在页缓存里，
掉电可能得到"新文件名 + 空内容"，长度/哈希对不上但文件"装好了"），以及
**rename 后 fsync 目录**（否则目录项本身可能回退）。后者拿不到目录句柄就跳过——
原子性由 rename 保证，fsync 只补掉电后的持久性。

**判据（`scripts/java_gate.sh`，都会失败）**：

1. `COMMIT-INJECT-CAUGHT`：`dest` 有旧内容、`.part` 故意不存在 ⇒ 必须抛 IOException
   且**旧文件逐字节不变**。把 `verifyAndCommit` 改回旧的 delete+rename 立刻挂
   （`AssertionError: 临时文件缺失时旧文件必须原样保留`）——这条钉的是"提交前不删旧"。
2. `COMMIT-ATOMIC-OK`：一次替换整块内容、能覆盖已存在的目标、不留临时文件。
3. `COMMIT-RECOVER-OK`：故意让块表写入失败（`chunks.json.new` 做成非空目录）⇒
   留下"数据已是新版 + 块表还是旧版"的中间态，二次运行必须自行收敛、不回落整包。
   这就是"块表最后提交"这条顺序约束的理由。
4. `COMMIT-PATH-OK`（结构判据）：源码里出现 `File.renameTo` 就失败——"先删后改"
   一旦回来，前三条还能"碰巧通过"，只有这条会立刻响。

注意 Android 侧 `java.nio.file` 自 **API 26** 起可用，正好是本模块的 `minSdk`；
再低的系统就得绕 `android.system.Os.rename`，那时 `ATOMIC_MOVE` 这条捷径不可用。
另：`.skversion` 仍是普通覆写（截断只会让版本读成"未知"，不破坏数据），不属于本条。

**M2 补记三（2026-11-16）：下载器只比哈希、不比字节数**

`downloadVerified` 原来只有一道闸：整包 sha256 与清单一致才落盘。问题是**哈希可以
缺席**——老服务端清单没有 `sha256`，这条路径返回 `verified=false` 然后照样
`commit(part, dest)`。于是连接中途被掐（移动网切换、代理超时、服务端
`Content-Length` 与实际不符）得到的截断 zip 会被当成"装好了"：解包到一半才报错，
或者装出一个缺文件的省。哈希管的是"内容对不对"，**管不了"有没有收全"**——这两件事
在协议上就是两个判据，缺一个都不是校验。

修法是三道字节数闸（全部不过就删 `.part`、绝不落盘）：

| 闸 | 判据 | 抓什么 |
|---|---|---|
| ① | `read <= 0` | 200 + 空体：最像"成功"的失败 |
| ② | `actual != read`（`part.length()` vs 实收） | 以后谁把 `FileOutputStream` 换成 `BufferedOutputStream` 又忘了 flush |
| ③ | `expect >= 0 && read != expect` | 截断下载。`expect` **优先取清单 `size`**（与 sha256 同源；服务端 chunked 不发 `Content-Length` 时它是唯一判据），没给才退回 `getContentLengthLong()` |

配套两处细节：`read` 必须提到 `try` 外（原来它是 `try` 块里的局部变量，外面根本
看不到）；传输中途抛的异常（服务端谎报长度 ⇒ 客户端 premature EOF）原来会**跳过所有
清理**直接冒出，`.part` 半包留在缓存目录里——现在用 `catch (IOException | RuntimeException)`
统一删半包再抛。`DownloadActivity` 也要把清单 `size` 传下去，否则第 ③ 闸在界面上
等于没接。

**判据（`SIZE-INJECT-CAUGHT`，会失败）**：三条负向 + 一条正向对照——

| 场景 | 期望 |
|---|---|
| 清单声明 7500、服务端如实给 5000 | 抛 IOException / 不落盘 / 不留 `.part` |
| 200 + 0 字节 | 同上（旧代码会落一个 0 字节 zip） |
| 服务端声明 7500、只发 5000 就断 | 同上（客户端可能自己抛 premature EOF） |
| **同一份 5000 字节、清单如实声明 5000** | **必须放行**（`verified=false`） |

最后一条是判据的"防作弊"：少了它，"一律拒绝"也能让前三条全绿。把三道闸临时改成
`if (false && ...)` 实测第一行就挂：

```
ASSERT-FAIL  实收 5000 != 清单 7500 必须抛 IOException        rc=1
```
两者还共用 `Prefs`（`server_base` / `auto_update` / `last_update_check` 等键，见 `Prefs.java:16-21`）：服务器地址留空就不发网络请求，勾选自动更新才每日最多查一次——配置集中在一处，新增开关不必散落到各 `Activity`。
判据用的是**纯十进制整数版本号**，不是时间戳也不是文件大小——与第 11 课「布尔判据用
展开数/里程/像素，时间只兜底」同一条纪律。发新版必须递增 `versionCode`，否则设备永远
判定「无需更新」（`build.gradle:29` 的注释专门提醒了下个版本用 2）。

### 3.6 分层纪律复核（第 11 课）

`android/` 与 `ui_qt/` 是**并列的两种前端**，都只调 `ui/` 暴露的 `app_*` API：
`app_init` / `app_render_to_buf` / `app_nav_*` / `app_search_query` / `mv_*`。
平台差异全在 `plat.c` 的 `__ANDROID__` 分支里（第 15 课 3.5），业务代码
**零 `#ifdef __ANDROID__`**。所以 `./scripts/check_layers.sh` 的依赖图完全不受影响——
新增一个前端并没有往 DAG 里加边，只是换了个调用者。

## ④ 与其他功能的联系

- **上游 · 第 15 课 / 第 7 课**：`plat.c` 的目录注入（3.5）是 Android 能启动的前提；
  `app_render_to_buf`（第 7 课为离屏截图加的缓冲渲染入口）在这里被复用成主渲染路径——
  当初为审计做的接口，如今直接撑起了第二个前端。
- **横切 · 第 10 课语音**：`voice_wire → say_dup → sk_tts_speak` 的接线不变，但
  `plat.c:1137` 的 Android 分支让它**只走 DRYRUN、不发声**（SELinux 禁 fork/exec、
  无 espeak）。所以 `SKEDADDLE_TTS_DRYRUN` 仍是验证接线通不通的可用判据，只是听不到声音。
- **横切 · 第 16 课字体 / alpha**：`if(a->font)` 文字门控、Wayland alpha 教训都在本课
  以 Android 形态复现了一次（3.2、3.3）。同一条根因在两个平台上换皮出现，值得记成判据。
- **下游 · 第 11 课门禁**：本工程未改 `src/`，regress 判据完全不受影响；这也解释了为什么
  Android 的验收要另立一套（APK 能否出、符号是否齐、JNI 契约是否对），见下方演示。

## 源码演进补记（2026-11-18 ~ 12-17）

> 本课主线定稿于 2026-11-07。以下改动影响 Android 段，读当前源码时以 `android/` 为准。

- **下载原子提交（11-16，`968861c`）**：`Downloader.java` 的 `AtomicCommit` 原子提交与实收字节数校验——下载半截断不污染已安装地图。落点：本课 §3.x 下载路径。
- **APK sha256 白名单（11-15）**：`Manifests.java` 清单 id 白名单与 `UpdateChecker.java` 的 APK sha256 校验——防止中间人替换 APK。落点：第 11 课（验收口径）。
- **蓝牙 SPP 不走虚拟 COM 口（11-25 ~ 11-27）**：Android 系统蓝牙栈是 BlueDroid/Broadcom，SPP 走 `BluetoothSocket` 的 `UUID.fromString("00001101-0000-1000-8000-00805F9B34FB")`，**没有**「配对后建 `/dev/ttyXXX` 虚拟口」这回事——Android 上必须用 `BluetoothAdapter` 直连。这与 Windows 虚拟 COM 口路径（第 10 课 §3.7）不共用代码，是平台抽象层（第 15 课）存在的意义：C 核心只认「NMEA 字节流」，至于是 TCP/串口/RFCOMM 哪种壳，由前端各自承担。
- **Piper TTS 仍走 DRYRUN（11-24 ~ 12-15）**：Android 上 `sk_tts_speak` 仍只走 DRYRUN 写盘、不起后台朗读线程（SELinux 限制 fork/exec，系统无 espeak/Piper）。真实发声留待接 Android `TextToSpeech`。落点：第 10 课、第 15 课。

## 演示、练习与验收

- **演示**（需 ARM64 Linux 构建机，命令见 `docs/android.md` §5.1）：
  1. `android/scripts/vendor-thirdparty.sh` 补齐 sqlite3 / protobuf-c → 跑
     `android/scripts/build-so-local.sh Release`；
  2. 检查产物：`libskedaddle.so` 为 aarch64 ELF（本机实测 1.86 MB），`readelf -d` 的
     NEEDED 只有 `liblog/libz/libm/libdl/libc`、**零 libc++**，`nm -D` 能列出全部 JNI 符号；
  3. `app-debug.apk`（实测 11.4 MB）→ `adb push products/graph` 到
     `/sdcard/Android/data/com.skedaddle.android/files/`，重启看首帧地图与中文标注。
- **练习**：
  ① **负向对照**：注释掉 `skedaddle_jni.cpp:51` 的 `sk_android_set_paths`，重跑——
     应出现「有图无字」或 `settings.ini` 落到错误目录，用可见现象证明注入承重；
  ② 去掉 `skedaddle_jni.cpp:107` 的 `|= 0xFF000000u`，观察整屏花屏，与第 16 课 Wayland
     截图对照（同一根因，两个后端）；
  ③ **契约自检**：本机无 NDK 时，用忠实复刻 NDK 的 `jni.h` 垫片（C++ `JNIEnv_` struct +
     inline 转发 `functions->X(this,...)`）配真实 `src/` 头，跑
     `g++ -std=c++17 -D__ANDROID__ -Wall -Wextra -fsyntax-only skedaddle_jni.cpp` 零告警。
     注意**真实 JDK 的 `jni.h` 在 C++ 模式下没有 inline 包装**，不足以校验 `env->Method()`
     写法，别拿它当 NDK 替身。
- **验收**：能画出「Java → JNI → `app_*` → C 核心」这条链，说清
  `sk_android_set_paths` 为什么必须早于 `app_init`、alpha 为什么必须补、thirdparty 为什么
  必须 vendor、以及为什么新增一个前端没有改动分层 DAG。

## 2026-11-15 安全补记（下载清单 / OTA）

- **清单 `id` 白名单**：`Manifests.validProvinceId()` 只允许 `[A-Za-z0-9._-]`，
  拒绝 `.`、`..` 和包含 `..` 的值。`id` 会进入 `new File(graphDir, id)` 与
  `new File(cacheDir, id + ".zip")`，不能再靠“服务端不会返回怪值”。
- **APK sha256**：`app/update.json` 新增可选 `sha256`；`UpdateChecker.downloadApk(ctx, url, sha256)`
  调用 `Downloader.downloadVerified()`，清单带哈希时整包校验一致才落盘。
  旧服务端不带该字段时仍兼容，但会记录“未校验”，只依赖 Android 安装器签名校验。
- **文档**：`docs/android.md` 的更新清单示例已加入 `sha256` 字段。

**验收**：`Manifests.java` 用 `android/tests/stub/org/json` 做 `javac` 编译；
真实 APK 安装仍需 ARM64 构建机 / 真机，不在本次静态改动范围内。

## 已知限制（v1，见 `docs/android.md` §9）

未接真实 GPS / NMEA（起终点靠屏幕点选）、离线 TTS 仅 DRYRUN、顶底栏为简易浮层、
minSdk 26、真机跑通尚未验证（本机只做到完整编译出 so + APK）。
