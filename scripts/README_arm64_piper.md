# ARM64 Linux Piper TTS 部署脚本

## 快速开始

```bash
git clone https://github.com/a-long-long/skedaddle.git
cd skedaddle
chmod +x scripts/setup_arm64_piper.sh
./scripts/setup_arm64_piper.sh
```

## 适用环境

| 项目 | 要求 |
|---|---|
| 架构 | aarch64（ARM64） |
| 内核 | Linux 4.19+ |
| glibc | ≥ 2.28（Ubuntu 18.04+） |
| 工具链 | gcc/g++（C++17）、cmake ≥ 3.13、make、git、wget |
| 网络 | 可访问 github.com、huggingface.co |

## 脚本做什么

| Step | 动作 | 耗时（估） |
|---|---|---|
| 0 | 环境检查（架构/glibc/工具链） | <1s |
| 1 | 下载 ONNX Runtime 1.17.1 aarch64（~20MB） | 1-3 min |
| 2 | 编译 piper-phonemize（含 espeak-ng） | 5-15 min |
| 3 | 下载中文模型 zh_CN-huayan-medium（~60MB） | 1-5 min |
| 4 | 生成环境变量文件 `env.sh` | <1s |
| 5 | 编译 skedaddle | 3-10 min |
| 6 | 跑 TTS 自检 | <5s |

**总计：10-30 分钟**（取决于网络和 CPU）。

## 部署后的目录结构

```
~/skedaddle_deps/                  ← WORK_DIR
├── onnxruntime-linux-aarch64-1.17.1/
│   ├── include/onnxruntime_cxx_api.h
│   └── lib/libonnxruntime.so
├── piper-phonemize/
│   └── install/
│       ├── include/piper-phonemize/phonemize.hpp
│       └── lib/libpiper_phonemize.a
└── env.sh                          ← 环境变量文件

skedaddle/
├── voices/
│   ├── zh_CN-huayan-medium.onnx    ← 中文女声模型
│   └── zh_CN-huayan-medium.onnx.json
└── build_arm64/
    ├── skedaddlegui                 ← GUI 主程序
    └── skedaddle_tts_selftest       ← TTS 自检工具
```

## 日常使用

```bash
# 每次启动前 source 环境变量
source ~/skedaddle_deps/env.sh

# 启动 GUI
./build_arm64/skedaddlegui
```

## 自定义配置

通过环境变量覆盖默认值：

```bash
# 自定义依赖安装目录
export WORK_DIR=/opt/skedaddle_deps
./scripts/setup_arm64_piper.sh

# 自定义模型（其他语言/音色）
export MODEL_URL="https://huggingface.co/rhasspy/piper-voices/resolve/v1.0.0/en/en_US/lessac/medium"
export MODEL_NAME="en_US-lessac-medium"
./scripts/setup_arm64_piper.sh
```

## 常见问题

### Q: glibc < 2.28 怎么办？

ONNX Runtime 1.17+ 要求 glibc ≥ 2.28。老系统（如 Ubuntu 16.04 / CentOS 7）：

```bash
# 用旧版 ONNX Runtime（脚本里改版本号）
export ONNXRUNTIME_VER="1.16.3"
./scripts/setup_arm64_piper.sh
```

### Q: 下载太慢？

用镜像或代理：

```bash
# HuggingFace 镜像（国内）
export HF_ENDPOINT=https://hf-mirror.com
# 脚本里 MODEL_URL 改成 $HF_ENDPOINT/rhasspy/piper-voices/...
```

### Q: 编译 piper-phonemize 失败？

检查依赖：

```bash
# Ubuntu/Debian
sudo apt install libespeak-ng-dev libpcre2-dev libjson-c-dev libfmt-dev libspdlog-dev

# CentOS/RHEL
sudo yum install espeak-ng-devel pcre2-devel json-c-devel fmt-devel spdlog-devel
```

### Q: TTS 自检失败？

```bash
# 检查模型文件是否存在
ls -lh voices/zh_CN-huayan-medium.onnx*

# 检查 LD_LIBRARY_PATH
source ~/skedaddle_deps/env.sh
echo $LD_LIBRARY_PATH

# 手动跑模型
piper --model voices/zh_CN-huayan-medium.onnx -f text.txt --output_file out.wav
```

### Q: 不用 Piper，回退 espeak-ng？

脚本不装 Piper 时，skedaddle 自动回退系统 espeak-ng：

```bash
sudo apt install espeak-ng-espeak
# skedaddle 检测到 piper 不在 PATH，自动用 espeak-ng
```

## 技术细节

### 双模式 TTS

skedaddle 的 TTS 支持两种模式，自动切换：

| 模式 | 条件 | 音质 | 依赖 |
|---|---|---|---|
| **C++ 嵌入** | ONNX Runtime + piper-phonemize 已编译 | ⭐⭐⭐⭐ 女声自然 | 编译时链接 |
| **subprocess** | 外部 piper.exe 在 PATH | ⭐⭐⭐⭐ 同上 | 运行时 spawn |
| **espeak-ng** | 以上都没有 | ⭐⭐ 机器音 | 系统包 |

脚本走的是 **C++ 嵌入**模式——编译时把 piper.cpp 链进 skedaddlegui，运行时零 subprocess 开销。

### 为什么不直接用 pip install piper-tts？

pip 装的 piper-tts 是 Python 包，需要 Python 运行时。本项目是纯 C/C++ 导航应用，不想引入 Python 依赖。C++ 嵌入模式：
- 零 Python 依赖
- 启动快（不用起 Python 解释器）
- 内存小（不加载 Python runtime）

### 模型许可证

`zh_CN-huayan-medium` 模型许可证：**CC-BY-SA 4.0**

发布 skedaddle 时需在"关于"页署名：
> Voice: zh_CN-huayan (CC-BY-SA 4.0) — Coqui TTS

## 卸载

```bash
# 删除依赖
rm -rf ~/skedaddle_deps

# 删除模型
rm -rf voices/

# 删除编译产物
rm -rf build_arm64/
```
