#!/usr/bin/env bash
# 外部消费回归: 在干净环境模拟外部用户两条路径消费 InduRTDB。
# 任一失败即退出非 0。可本地运行, 也可挂入 CI。
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
PREFIX="$WORK/install"
JOBS="$(nproc)"

echo "== [1/5] 构建并安装 InduRTDB -> $PREFIX =="
cmake -S "$REPO_ROOT" -B "$WORK/indurtdb-build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" > /dev/null
cmake --build "$WORK/indurtdb-build" -j"$JOBS" > /dev/null
cmake --install "$WORK/indurtdb-build" --prefix "$PREFIX" > /dev/null

echo "== [2/5] find_package 消费 starter =="
cmake -S "$REPO_ROOT/templates/indurtdb-starter" -B "$WORK/starter-fp" \
    -DCMAKE_PREFIX_PATH="$PREFIX" > /dev/null
cmake --build "$WORK/starter-fp" -j"$JOBS" > /dev/null
"$WORK/starter-fp/starter"

echo "== [3/5] find_package 消费 rtdbd_embed（issue #42） =="
mkdir -p "$WORK/embed-consumer"
cat > "$WORK/embed-consumer/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.15)
project(embed_consumer C)
find_package(InduRTDB REQUIRED)
add_executable(embed_consumer main.c)
target_link_libraries(embed_consumer PRIVATE InduRTDB::rtdbd_embed)
EOF
cat > "$WORK/embed-consumer/main.c" <<'EOF'
#include <string.h>
#include <rtdbd/rtdbd_embed.h>
int main(void)
{
    rtdbd_embed_cfg_t cfg;
    rtdbd_embed_cfg_init(&cfg);
    if (!cfg.instance || strcmp(cfg.instance, "default") != 0) return 1;
    if (!rtdbd_embed_strerror(RTDBD_EMBED_OK) ||
        strcmp(rtdbd_embed_strerror(RTDBD_EMBED_OK), "ok") != 0) return 1;
    /* issue #44：ABI/结构/能力/新 API 符号链接消费 */
    if (RTDBD_EMBED_ABI_VERSION < 2u) return 2;
    if (sizeof(rtdbd_embed_change_t) != 72u) return 3;
    if (sizeof(rtdbd_embed_write_req_t) != 64u) return 4;
    if (sizeof(rtdbd_embed_write_resp_t) != 32u) return 5;
    uint64_t caps = rtdbd_embed_capabilities(NULL);
    if (!(caps & (RTDBD_EMBED_CAP_DISPATCH_WRITE | RTDBD_EMBED_CAP_READ |
                  RTDBD_EMBED_CAP_LIST | RTDBD_EMBED_CAP_CATALOG |
                  RTDBD_EMBED_CAP_WAKEUP | RTDBD_EMBED_CAP_CHANGE_SOURCE)))
        return 6;
    if (!rtdbd_embed_result_strerror(RTDBD_EMBED_RESULT_OK) ||
        strcmp(rtdbd_embed_result_strerror(RTDBD_EMBED_RESULT_OK), "ok") != 0)
        return 7;
    rtdbd_runtime_t *rt = NULL;
    if (rtdbd_embed_prepare(NULL, &rt) != RTDBD_EMBED_ERR_ARG) return 8;
    if (rtdbd_embed_wakeup(NULL) != RTDBD_EMBED_ERR_ARG) return 9;
    return 0;
}
EOF
cmake -S "$WORK/embed-consumer" -B "$WORK/embed-side" \
    -DCMAKE_PREFIX_PATH="$PREFIX" > /dev/null
cmake --build "$WORK/embed-side" -j"$JOBS" > /dev/null
"$WORK/embed-side/embed_consumer"

echo "== [4/5] pkg-config 解析 =="
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig"
pkg-config --exists --print-errors indurtdb
echo "pkg-config modversion: $(pkg-config --modversion indurtdb)"
PC_PREFIX="$(pkg-config --variable=prefix indurtdb)"
echo "pkg-config prefix: $PC_PREFIX"
if [ "$PC_PREFIX" != "$PREFIX" ]; then
    echo "ERROR: .pc prefix ($PC_PREFIX) != install prefix ($PREFIX)" >&2
    exit 1
fi
echo "prefix consistency OK"

echo "== [5/5] FetchContent 消费 starter (离线 SOURCE_DIR) =="
cmake -S "$REPO_ROOT/templates/indurtdb-starter" -B "$WORK/starter-fc" \
    -DSTARTER_USE_FETCHCONTENT=ON -DINDURTDB_SOURCE_DIR="$REPO_ROOT" > /dev/null
cmake --build "$WORK/starter-fc" -j"$JOBS" > /dev/null
"$WORK/starter-fc/starter"

echo "ALL CONSUMPTION PATHS OK"
