#!/usr/bin/env bash
# 长稳压测采样脚本：跑指定时长，每 5 秒采样一次进程 RSS，输出 CSV。
#
# 用法：
#   ./soak.sh 3600                      # 采样 1 小时（服务需已启动）
#   ./soak.sh 60 ./build_bench/bench_client   # 同时跑压测客户端
#
# 目的：看 RSS 是否单调上涨（内存泄漏）、p99 是否随时间漂移。

set -euo pipefail

DURATION="${1:-3600}"
CLIENT="${2:-}"
INTERVAL=5
OUT="soak_$(date +%Y%m%d_%H%M%S).csv"

echo "ts,gateway_rss_kb,backend_rss_kb,backend_cpu" > "$OUT"

sample() {
    local gw be cpu
    gw=$(pgrep -f AgentRuntimeGateway | head -1 || true)
    be=$(pgrep -f AgentRuntimeBackend | head -1 || true)
    if [[ -n "${gw}" ]]; then
        gw_rss=$(ps -o rss= -p "$gw" 2>/dev/null | tr -d ' ')
    else
        gw_rss=0
    fi
    if [[ -n "${be}" ]]; then
        be_rss=$(ps -o rss= -p "$be" 2>/dev/null | tr -d ' ')
        cpu=$(ps -o %cpu= -p "$be" 2>/dev/null | tr -d ' ')
    else
        be_rss=0
        cpu=0
    fi
    echo "$(date +%s),${gw_rss:-0},${be_rss:-0},${cpu:-0}" >> "$OUT"
}

if [[ -n "$CLIENT" ]]; then
    echo "starting client: $CLIENT"
    ("$CLIENT" > /dev/null 2>&1) &
    CLIENT_PID=$!
fi

END=$(( $(date +%s) + DURATION ))
while [[ $(date +%s) -lt $END ]]; do
    sample
    sleep "$INTERVAL"
done

if [[ -n "${CLIENT_PID:-}" ]]; then
    kill "$CLIENT_PID" 2>/dev/null || true
fi

echo "采样完成：$OUT"
echo "--- 首尾对比（RSS 是否上涨）---"
head -2 "$OUT" | tail -1
tail -1 "$OUT"
