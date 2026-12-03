#!/usr/bin/env bash
# 一键拉起两个项目 + 跑通一条 agent 链路
#
#   ./scripts/start_all.sh            # 启动并自测
#   ./scripts/start_all.sh --stop     # 停止全部
#
# 依赖：已经构建过的两个仓库（缺了会自动构建）
#   ~/AgentInferKV2   推理服务（serving + KV 调度）
#   ~/AgentRuntime2   任务运行时（backend + gateway）
# 可用 KV_DIR / RT_DIR 覆盖路径。

set -uo pipefail

RT_DIR="${RT_DIR:-$(cd "$(dirname "$0")/.." && pwd)}"
KV_DIR="${KV_DIR:-$(cd "$RT_DIR/.." && pwd)/AgentInferKV2}"
LOG_DIR="${LOG_DIR:-/tmp/agent_demo}"
MODEL="${MODEL:-$HOME/models/qwen2.5-0.5b-instruct-q4_k_m.gguf}"
KV_PORT="${KV_PORT:-18081}"
GW_PORT="${GW_PORT:-8080}"
BE_PORT="${BE_PORT:-9001}"
REDIS_PORT="${REDIS_PORT:-6379}"

mkdir -p "$LOG_DIR"
PIDS=()

log()  { printf '\033[1;36m[%s]\033[0m %s\n' "$(date +%H:%M:%S)" "$*"; }
fail() { printf '\033[1;31m[FAIL]\033[0m %s\n' "$*" >&2; }

wait_port() {  # wait_port <port> <name> <seconds>
    local port="$1" name="$2" secs="${3:-60}"
    for _ in $(seq 1 "$secs"); do
        if (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then exec 3>&- 3<&-; return 0; fi
        sleep 1
    done
    fail "$name 在 ${secs}s 内没有监听 $port"
    return 1
}

stop_all() {
    log "停止服务"
    pkill -f "agentinferkv_serving" 2>/dev/null || true
    pkill -f "AgentRuntimeBackend"  2>/dev/null || true
    pkill -f "AgentRuntimeGateway"  2>/dev/null || true
    if [ -f "$LOG_DIR/redis.pid" ]; then
        redis-cli -p "$REDIS_PORT" shutdown nosave >/dev/null 2>&1 || true
        rm -f "$LOG_DIR/redis.pid"
    fi
    log "已停止"
}

if [ "${1:-}" = "--stop" ]; then stop_all; exit 0; fi

# ── 0. 前置检查 ──
[ -d "$KV_DIR" ] || { fail "找不到推理项目：$KV_DIR（用 KV_DIR=... 指定）"; exit 1; }
[ -f "$MODEL" ]  || { fail "找不到模型：$MODEL（用 MODEL=... 指定）"; exit 1; }

port_busy() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null && { exec 3>&- 3<&-; return 0; } || return 1; }

for pair in "$KV_PORT:推理服务" "$BE_PORT:backend" "$GW_PORT:gateway"; do
    port="${pair%%:*}"; name="${pair##*:}"
    if port_busy "$port"; then
        fail "端口 $port 已被占用（$name）。先跑 $0 --stop，或用环境变量换端口："
        fail "  KV_PORT=18091 BE_PORT=19001 GW_PORT=18085 $0"
        exit 1
    fi
done

port_busy() { (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null && { exec 3>&- 3<&-; return 0; } || return 1; }

for pair in "$KV_PORT:推理服务" "$BE_PORT:backend" "$GW_PORT:gateway"; do
    port="${pair%%:*}"; name="${pair##*:}"
    if port_busy "$port"; then
        fail "端口 $port 已被占用（$name）。先跑 $0 --stop，或用环境变量换端口："
        fail "  KV_PORT=18091 BE_PORT=19001 GW_PORT=18085 $0"
        exit 1
    fi
done

# ── 1. Redis ──
if redis-cli -p "$REDIS_PORT" ping >/dev/null 2>&1; then
    log "Redis 已在运行（$REDIS_PORT）"
else
    log "启动 Redis"
    redis-server --port "$REDIS_PORT" --daemonize yes --save '' >/dev/null 2>&1 \
        || { fail "Redis 启动失败"; exit 1; }
    echo "started" > "$LOG_DIR/redis.pid"
fi

# ── 2. 推理服务 ──
log "启动推理服务（$KV_PORT）"
if [ ! -x "$KV_DIR/build_real/agentinferkv_serving" ]; then
    log "构建推理服务（首次较慢）"
    (cd "$KV_DIR" && cmake -S . -B build_real -DUSE_LLAMA_CPP=ON >/dev/null && \
     cmake --build build_real -j"$(nproc)" --target agentinferkv_serving) || { fail "构建失败"; exit 1; }
fi
(cd "$KV_DIR" && setsid nohup ./build_real/agentinferkv_serving "$MODEL" "$KV_PORT" \
    --blocks=128 --ctx=2048 --max-new=128 > "$LOG_DIR/serving.log" 2>&1 &)
wait_port "$KV_PORT" "推理服务" 90 || { tail -5 "$LOG_DIR/serving.log"; exit 1; }
log "推理服务就绪"

# ── 3. Runtime backend ──
log "启动 Runtime backend（$BE_PORT）"
if [ ! -x "$RT_DIR/build/AgentRuntimeBackend" ]; then
    log "构建 Runtime"
    (cd "$RT_DIR" && cmake -S . -B build >/dev/null && cmake --build build -j"$(nproc)") \
        || { fail "构建失败"; exit 1; }
fi
(cd "$RT_DIR" && setsid nohup ./build/AgentRuntimeBackend --port="$BE_PORT" --bind-host=127.0.0.1 \
    --redis-host=127.0.0.1 --redis-port="$REDIS_PORT" \
    --llm-endpoint="http://127.0.0.1:$KV_PORT/v1/chat/completions" \
    > "$LOG_DIR/backend.log" 2>&1 &)
wait_port "$BE_PORT" "backend" 30 || { tail -5 "$LOG_DIR/backend.log"; exit 1; }
sleep 2   # 等它向 Redis 注册
log "backend 就绪"

# ── 4. Runtime gateway ──
log "启动 Runtime gateway（$GW_PORT）"
(cd "$RT_DIR" && setsid nohup ./build/AgentRuntimeGateway --port="$GW_PORT" --bind-host=127.0.0.1 \
    --redis-host=127.0.0.1 --redis-port="$REDIS_PORT" \
    --static-backends="127.0.0.1:$BE_PORT" > "$LOG_DIR/gateway.log" 2>&1 &)
wait_port "$GW_PORT" "gateway" 30 || { tail -5 "$LOG_DIR/gateway.log"; exit 1; }
log "gateway 就绪"

# ── 5. 自测一条完整链路 ──
echo
log "自测：agent 任务（客户端 → 网关 → backend → 循环 → 推理服务）"
python3 "$RT_DIR/tools/e2e_client.py" "agent:24 层 2 头 64 维 fp16 每 token 多少字节" "$GW_PORT"

log "自测：普通任务（不走 agent 循环）"
python3 "$RT_DIR/tools/e2e_client.py" "hello" "$GW_PORT"

echo
log "全部就绪"
cat <<EOF

  推理服务   http://127.0.0.1:$KV_PORT   (POST /v1/completions, /v1/chat/completions, GET /metrics)
  网关      127.0.0.1:$GW_PORT            (二进制协议，tools/e2e_client.py 可直接发)
  日志      $LOG_DIR/{serving,backend,gateway}.log
  停止      $0 --stop
EOF
