# 跨服务调用：Runtime 执行 Agent 任务

## 链路

```
客户端 ──二进制协议──> Gateway(8080) ──> Backend(9001)
                                            │  input 以 "agent:" 开头
                                            ▼
                                    AgentLoop（工具循环，最多 3 轮）
                                            │ HTTP /v1/chat/completions
                                            ▼
                             AgentInferKV serving(18081)
                                            │
                                            ▼
                                    llama.cpp + qwen
```

## 怎么跑

```bash
# 1) 推理服务（另一个仓库）
cd ~/AgentInferKV2 && ./scripts/serve.sh
# 2) Redis + 后端 + 网关
redis-server --port 6379 --daemonize yes
cd ~/AgentRuntime2
./build/AgentRuntimeBackend --port=9001 --redis-host=127.0.0.1 \
    --llm-endpoint="http://127.0.0.1:18081/v1/chat/completions"
./build/AgentRuntimeGateway --port=8080 --redis-host=127.0.0.1 \
    --static-backends=127.0.0.1:9001
# 3) 发任务
python3 tools/e2e_client.py "agent:24 层 2 头 64 维 fp16 每 token 多少字节" 8080
```

## 实测

| 输入 | 结果 |
|---|---|
| `agent:24 层 2 头 64 维 fp16 每 token 多少字节` | **`12288 B/token`** |
| `hello`（普通任务） | 走单次补全，返回模型文本 |

**链路：客户端 → 网关 → 后端 → Agent 循环 → HTTP → 推理服务 → llama.cpp，全程真实。**

## 设计要点

| 点 | 为什么 |
|---|---|
| 默认不改变行为 | 只有 `agent:` 前缀走工具循环，老任务不受影响 |
| 计算类工具直接返回 | 结果是确定的（12288），不需要模型再“总结”一遍 |
| 取消能穿透 | 每轮都检查 `CancellationToken`，取消后立即返回 |
| 超时由 LlamaClient 控制 | 120s，覆盖 4B 首次加载 |

## 已知边界

1. **工具是本地硬编码的**（calc_kv_bytes / service_status），没有动态注册；
2. **模型选择不稳定**：0.5B 经常答非所问，靠"答案校验 + 工具兜底"兜住；
3. **单机部署**：两个服务在同一台机器，没有跨机调用；
4. **没有重试**：上游挂了任务直接失败（`AGENT_LOOP_NO_ANSWER`）。

## 面试怎么说

> “任务运行时能执行 agent 任务：客户端发 `agent:` 任务，后端跑工具循环，
> 通过 HTTP 调我的推理服务，服务侧管 KV 和调度。
> 计算类工具的结果直接返回，不经过模型二次加工；取消信号每轮都检查。
> 实测 24 层 2 头 64 维的模型，返回 12288 B/token。”
