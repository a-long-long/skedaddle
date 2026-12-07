#!/bin/bash
# scripts/setup_arm64_piper.sh
#
# 在 ARM64 Linux（4.19 内核）机器上一键部署 Piper TTS + 编译 skedaddle。
#
# 用法：
#   chmod +x scripts/setup_arm64_piper.sh
#   ./scripts/setup_arm64_piper.sh
#
# 前置条件：
#   - git, cmake (>=3.13), gcc/g++ (C++17), make, wget 已装
#   - 网络可访问 github.com / huggingface.co
#   - 已 clone skedaddle repo 并 cd 到 repo 根目录

set -e

# ============ 配置区（按实际路径修改）============
SK_REPO="${SK_REPO:-$(pwd)}"                  # skedaddle repo 根目录
WORK_DIR="${WORK_DIR:-$HOME/skedaddle_deps}"  # 依赖安装目录
ONNXRUNTIME_VER="1.17.1"                       # ONNX Runtime 版本
MODEL_URL="https://huggingface.co/rhasspy/piper-voices/resolve/v1.0.0/zh/zh_CN/huayan/medium"
MODEL_NAME="zh_CN-huayan-medium"

echo "=============================================="
echo "  Piper TTS ARM64 部署脚本"
echo "  repo: $SK_REPO"
echo "  deps: $WORK_DIR"
echo "=============================================="

# ============ Step 0: 环境检查 ============
echo ""
echo "[Step 0] 环境检查"
ARCH=$(uname -m)
echo "  架构: $ARCH"
if [ "$ARCH" != "aarch64" ]; then
    echo "  ⚠️  非 aarch64 架构，脚本可能不适用（继续执行）"
fi

GLIBC_VER=$(ldd --version | head -1 | awk '{print $NF}')
echo "  glibc: $GLIBC_VER"
# ONNX Runtime 1.17 要求 glibc >= 2.28
MAJOR=$(echo $GLIBC_VER | cut -d. -f1)
MINOR=$(echo $GLIBC_VER | cut -d. -f2)
if [ "$MAJOR" -lt 2 ] || ([ "$MAJOR" -eq 2 ] && [ "$MINOR" -lt 28 ]); then
    echo "  ⚠️  glibc < 2.28，ONNX Runtime $ONNXRUNTIME_VER 可能跑不了"
    echo "  建议降级到 ONNX Runtime 1.16.3"
fi

for cmd in git cmake g++ make wget; do
    if ! command -v $cmd &> /dev/null; then
        echo "  ✗ 缺少 $cmd，请先安装"
        exit 1
    fi
done
echo "  ✓ 环境检查通过"

mkdir -p "$WORK_DIR"
cd "$WORK_DIR"

# ============ Step 1: 下载 ONNX Runtime aarch64 ============
echo ""
echo "[Step 1] 下载 ONNX Runtime aarch64"
ORT_DIR="$WORK_DIR/onnxruntime-linux-aarch64-$ONNXRUNTIME_VER"
if [ -d "$ORT_DIR" ]; then
    echo "  ✓ 已存在，跳过"
else
    wget -q --show-progress "https://github.com/microsoft/onnxruntime/releases/download/v$ONNXRUNTIME_VER/onnxruntime-linux-aarch64-$ONNXRUNTIME_VER.tgz"
    tar xzf "onnxruntime-linux-aarch64-$ONNXRUNTIME_VER.tgz"
    echo "  ✓ 解压完成: $ORT_DIR"
fi

# 验证
if [ ! -f "$ORT_DIR/include/onnxruntime_cxx_api.h" ]; then
    echo "  ✗ onnxruntime_cxx_api.h 未找到"
    exit 1
fi
if [ ! -f "$ORT_DIR/lib/libonnxruntime.so" ]; then
    echo "  ✗ libonnxruntime.so 未找到"
    exit 1
fi
echo "  ✓ ONNX Runtime 就绪"

# ============ Step 2: 编译 piper-phonemize（含 espeak-ng）============
echo ""
echo "[Step 2] 编译 piper-phonemize"
PP_DIR="$WORK_DIR/piper-phonemize"
if [ -f "$PP_DIR/build/lib/libpiper_phonemize.a" ]; then
    echo "  ✓ 已编译，跳过"
else
    if [ ! -d "$PP_DIR" ]; then
        git clone --depth 1 https://github.com/rhasspy/piper-phonemize.git
    fi
    cd "$PP_DIR"
    mkdir -p build && cd build
    cmake .. -DCMAKE_INSTALL_PREFIX="$PP_DIR/install" -DBUILD_TESTING=OFF
    make -j$(nproc)
    make install
    echo "  ✓ 编译完成: $PP_DIR/install"
fi

# 验证
if [ ! -f "$PP_DIR/install/include/piper-phonemize/phonemize.hpp" ]; then
    echo "  ✗ phonemize.hpp 未找到"
    exit 1
fi
echo "  ✓ piper-phonemize 就绪"

# ============ Step 3: 下载中文模型 ============
echo ""
echo "[Step 3] 下载中文模型"
VOICES_DIR="$SK_REPO/voices"
mkdir -p "$VOICES_DIR"
MODEL_FILE="$VOICES_DIR/$MODEL_NAME.onnx"
CONFIG_FILE="$VOICES_DIR/$MODEL_NAME.onnx.json"

if [ -f "$MODEL_FILE" ] && [ -f "$CONFIG_FILE" ]; then
    echo "  ✓ 模型已存在，跳过"
else
    wget -q --show-progress "$MODEL_URL/$MODEL_NAME.onnx" -O "$MODEL_FILE"
    wget -q --show-progress "$MODEL_URL/$MODEL_NAME.onnx.json" -O "$CONFIG_FILE"
    echo "  ✓ 模型下载完成"
fi
echo "  模型: $MODEL_FILE ($(du -h "$MODEL_FILE" | cut -f1))"

# ============ Step 4: 导出环境变量 ============
echo ""
echo "[Step 4] 导出环境变量"
cat > "$WORK_DIR/env.sh" <<EOF
export ONNXRUNTIME_ROOT="$ORT_DIR"
export PIPER_PHONEMIZE_ROOT="$PP_DIR/install"
export SKEDADDLE_PIPER_MODEL="$MODEL_FILE"
export LD_LIBRARY_PATH="\$ONNXRUNTIME_ROOT/lib:\$LD_LIBRARY_PATH"
EOF
echo "  ✓ 环境变量写入 $WORK_DIR/env.sh"
echo "  编译前请执行: source $WORK_DIR/env.sh"

# ============ Step 5: 编译 skedaddle ============
echo ""
echo "[Step 5] 编译 skedaddle"
source "$WORK_DIR/env.sh"

cd "$SK_REPO"
BUILD_DIR="$SK_REPO/build_arm64"
mkdir -p "$BUILD_DIR"

cmake -B "$BUILD_DIR" -S "$SK_REPO"
cmake --build "$BUILD_DIR" -j$(nproc) 2>&1 | tail -20

# ============ Step 6: 验证 ============
echo ""
echo "[Step 6] 验证"
if [ -f "$BUILD_DIR/skedaddle_tts_selftest" ]; then
    echo "  跑 TTS 自检:"
    "$BUILD_DIR/skedaddle_tts_selftest" || echo "  ⚠️ 自检失败，检查日志"
else
    echo "  ✗ skedaddle_tts_selftest 未编译成功"
fi

echo ""
echo "=============================================="
echo "  部署完成！"
echo "=============================================="
echo ""
echo "日常使用："
echo "  source $WORK_DIR/env.sh"
echo "  $BUILD_DIR/skedaddlegui"
echo ""
echo "TTS 模型位置: $MODEL_FILE"
