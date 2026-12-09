#!/bin/bash
# build/build.sh
# Usage:
#   ./build.sh v4l2_test Debug
#   ./build.sh mpp_test Release
#   ./build.sh mpp_encoder_capacity_test Release
#   ./build.sh mpp_encoder_dmabuf_test Release
#   ./build.sh mpp_latency_statistics_test Release OFF
#   ./build.sh media_frame_source_stats_test Release OFF
#   ./build.sh video_pipeline_stats_test Release OFF
#   ./build.sh video_frame_rate_plan_test Release OFF
#   ./build.sh gateway_config_test Release OFF
#   ./build.sh gateway_config_report_test Release OFF
#   ./build.sh gateway_pipeline_integration_test Release
#   ./build.sh media_capability_test Release
#   ./build.sh rtsp_gateway Release
#   ./build.sh dual_output_test Release
#   ./build.sh audio_multi_encoder_test Release
#   ./build.sh audio_playback_test Release
#   ./build.sh audio_decoder_test Release
#   ./build.sh audio_processing_test Release
#   ./build.sh audio_processing_replay_test Release
#   ./build.sh audio_processing_duplex_test Release
#   ./build.sh audio_playback_timing_test Release OFF
#   ./build.sh gb28181_device Release
#   ./build.sh webrtc_peerconnection_test Release
#   ./build.sh webrtc_ws_server_test Release
#   ./build.sh webrtc_audio_receiver_test Release
#   ./build.sh all Release
#   ./build.sh clean

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

PROJECT_ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD_DIR=${PROJECT_ROOT}/build/output
TOOLCHAIN_FILE=${PROJECT_ROOT}/build/rk3568.cmake
RK3568_TOOLCHAIN_ROOT=/home/topeet/source_code/linux/rk356x_linux/rk356x_linux/prebuilts/gcc/linux-x86/aarch64/gcc-buildroot-9.3.0-2020.03-x86_64_aarch64-rockchip-linux-gnu
RK3568_TOOLCHAIN_HOST_LIB=${RK3568_TOOLCHAIN_ROOT}/lib

BUILD_TARGET=${1:-"all"}
BUILD_TYPE=${2:-"Release"}
CROSS_COMPILE=${3:-"ON"}

if [ "${BUILD_TARGET}" = "clean" ]; then
    echo -e "${YELLOW}=== Cleaning build output ===${NC}"
    rm -rf "${BUILD_DIR}"
    echo -e "${GREEN}Clean finished${NC}"
    exit 0
fi

if [ "${BUILD_TYPE}" != "Debug" ] && [ "${BUILD_TYPE}" != "Release" ]; then
    echo -e "${RED}BUILD_TYPE must be Debug or Release${NC}"
    exit 1
fi

mkdir -p "${BUILD_DIR}"
cd "${BUILD_DIR}"

echo -e "${YELLOW}=== CMake configure: target=${BUILD_TARGET}, type=${BUILD_TYPE} ===${NC}"
cmake_cmd="cmake ${PROJECT_ROOT} -DCMAKE_BUILD_TYPE=${BUILD_TYPE} -DBUILD_TARGET=${BUILD_TARGET}"

if [ "${CROSS_COMPILE}" = "ON" ]; then
    export LD_LIBRARY_PATH=${RK3568_TOOLCHAIN_HOST_LIB}:${LD_LIBRARY_PATH}
    cmake_cmd="${cmake_cmd} -DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN_FILE}"
    echo -e "${YELLOW}Cross compile enabled with RK3568 toolchain${NC}"
    echo "Toolchain host library path: ${RK3568_TOOLCHAIN_HOST_LIB}"
else
    cmake_cmd="${cmake_cmd} -DCMAKE_TOOLCHAIN_FILE=''"
    echo -e "${YELLOW}Using host compiler${NC}"
fi

# 默认链接依赖目录里的 RTSP 库，同时覆盖已有构建目录缓存的源码路径。
rtsp_source_arg="-DRTSP_SERVER_SOURCE_DIR:PATH=${RTSP_SERVER_SOURCE_DIR:-}"
echo "Running: ${cmake_cmd} ${rtsp_source_arg}"
${cmake_cmd} "${rtsp_source_arg}"
if [ $? -ne 0 ]; then
    echo -e "${RED}CMake configure failed${NC}"
    exit 1
fi

echo -e "${YELLOW}=== Building ===${NC}"
make -j"$(nproc)"
if [ $? -ne 0 ]; then
    echo -e "${RED}Build failed${NC}"
    exit 1
fi

echo -e "${GREEN}=== Build succeeded ===${NC}"
echo "Artifacts: ${BUILD_DIR}"
ls -l "${BUILD_DIR}" | grep -E "v4l2_test|mpp_test|mpp_encoder_capacity_test|mpp_encoder_dmabuf_test|mpp_latency_statistics_test|media_frame_source_stats_test|video_pipeline_stats_test|video_frame_rate_plan_test|gateway_pipeline_integration_test|gateway_config_test|gateway_config_report_test|media_capability_test|rtsp_gateway|dual_output_test|audio_capture_test|audio_pipeline_test|audio_multi_encoder_test|audio_playback_test|audio_decoder_test|audio_processing_test|audio_processing_replay_test|audio_processing_duplex_test|audio_playback_timing_test|gb28181_device|webrtc_peerconnection_test|webrtc_ws_server_test|webrtc_audio_receiver_test"
