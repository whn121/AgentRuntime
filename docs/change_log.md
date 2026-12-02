# v2 全部改动说明（学习用）

> 规则：v1 不动，所有改动只在 `~/AgentInferKV2` 和 `~/AgentRuntime2`。
> 每条格式：**改了什么 → 为什么 → 好处 → 面试怎么说**。

---

# 一、AgentInferKV2

## 1. 代码：分片 prefill（chunked prefill）

| 文件 | 改动 |
|---|---|
| `include/Interfaces.h` | `Request` 加 `prefilled_tokens`；接口加 `PrefillChunk(req, view, start, count)`（默认退化为整段） |
| `include/SimulatedExecutor.h/.cpp` | 实现 `PrefillChunk`：按本次 count 计成本，固定开销只在第一片收 |
| `include/SimulationLoop.h` | `SetChunkPrefill(n)` + 成员 `chunk_tokens_` |
| `src/SimulationLoop.cpp` | ① 启动 prefill 只算第一片；② 事件里没喂完就继续下一片（不进 `FinishPrefill`）；③ 抢占重排时进度清零 |

**为什么**：原来一次 prefill 整个 prompt，长请求会把调度周期占满。
**好处**：prefill 可被切成多段，调度器在段与段之间有机会处理别的请求。
**面试怎么说**：
> "我实现了分片 prefill：`prefilled_tokens` 记录进度，每次事件只喂一段，喂完才进 decode。"
> **诚实补充**：我的模拟器里没测出收益，因为成本是按请求记的、没有共享算力预算（见 3.1）。

## 2. 工具：三个可跑的对照程序

| 工具 | 干什么 | 跑出来什么 |
|---|---|---|
| `tools/ablation_matrix.cpp` | 缓存×批模式×抢占×池大小 24 组对照 | cache 开启吞吐 96→504 rps；victim 抢占远多于 self |
| `tools/chunk_demo.cpp` | 只改 chunk 大小 | 全部指标一致 → 证明"没有共享算力模型" |
| `tools/paged_attention_ref.cpp` | 连续 KV vs 分页 KV 的 attention | `max_abs_diff = 0`，证明 block table 只是改寻址 |

**面试怎么说**：
> "分页只改寻址不改数学——我写了个参考实现，block table 乱序时结果完全一致。"

## 3. 文档

### 3.1 `docs/continuous_batching_design.md`
设计 + 伪代码 + 验收标准 + **第 8 节的实测结论**（为什么没测出收益、要补什么）。
**这条最重要**：它把"没做出效果"变成了"我知道为什么没效果"。

### 3.2 `docs/multilevel_kv_design.md`
recompute vs swap vs 取消 三种策略的取舍；多级 KV（GPU→Host）的数据结构与触发点。

### 3.3 `docs/vllm_comparison.md`
vLLM 的 block_manager / scheduler / prefix caching 与我的实现逐项对比。
**核心差异**：vLLM 靠"指针共享"，我靠 `seq_cp` 复制。

### 3.4 `docs/cluster_design.md`
多机怎么拆：块表分片、全局前缀索引、跨机拉 KV、P/D 分离。

### 3.5 `docs/rag_notes.md`
RAG 一页速览（服务层不考，只求能接话）。

---

# 二、AgentRuntime2

## 4. 代码：轮询 → 负载感知路由（least-inflight）

| 文件 | 改动 |
|---|---|
| `include/Gateway/GatewayState.h` | `BackendEntry` 加 `int inflight` |
| 同上 | `pick_backend()` 从"轮询"改成"选在途最少的"；新增 `release_backend()` |
| `src/gateway_main.cpp` | 后端回包（终态）时 `inflight--` |

**为什么**：轮询假设请求开销相同；长请求会占住后端更久，轮询会把新请求压到已经堆积的后端上。
**好处**：近似 K8s 的 `least_request` 策略，长请求场景下 p99 更稳。
**面试怎么说**：
> "网关选后端从轮询改成 least-inflight：用当前在途数近似排队长度，回包时归还。
> 这和 K8s Service 的 least_request 是同一个思路。"

**注意**：`TASK_ACCEPTED` 不算终态，不归还；只有终态响应才 `inflight--`。

## 5. 部署：容器化 + K8s

| 文件 | 作用 |
|---|---|
| `deploy/gateway.Dockerfile` | 多阶段构建，运行镜像不含 gcc/cmake，非 root 运行 |
| `deploy/backend.Dockerfile` | 同上 |
| `deploy/docker-compose.yml` | gateway + backend×2 + mysql + redis，带 healthcheck 依赖顺序 |
| `deploy/k8s/10-namespace-secret.yaml` | 命名空间 + Secret（密码不写进 Deployment） |
| `deploy/k8s/20-backend.yaml` | Deployment(3 副本) + 滚动更新 + 探针 + requests/limits + headless Service |
| `deploy/k8s/30-gateway.yaml` | Deployment(2 副本) + NodePort Service |
| `deploy/k8s/40-hpa.yaml` | 按 CPU 扩缩容，含 scaleDown 稳定窗口 |
| `deploy/README.md` | 操作步骤 + 验证清单 + **局限说明** |

**为什么**：服务层 JD 基本都写 K8s/Docker；"我部署过、调过探针和 HPA"比"我学过"值钱。
**好处**：简历上能写"容器化 + K8s 部署，滚动更新/探针/HPA"。
**面试怎么说**：
> "两个服务容器化后上 K8s：Deployment 管副本和滚动更新，readiness 保证就绪才接流量，
> HPA 按 CPU 扩到 8 个；MySQL/Redis 目前是单实例，这是我知道的局限。"

## 6. 文档与脚本

| 文件 | 内容 |
|---|---|
| `docs/failure_matrix.md` | 10 格故障注入矩阵 + TSan 结果（13/13 无 race） |
| `docs/distributed_observability.md` | 多网关、trace_id、指标三件套 |
| `bench/soak.sh` | 长稳采样（RSS 曲线），看内存泄漏 |
| `docs/学习计划.md` | 8 块学习路线 |

---

# 三、学习顺序（建议）

| 顺序 | 内容 | 为什么先学这个 |
|---|---|---|
| 1 | `paged_attention_ref` + `docs/vllm_comparison.md` | 面试最常问"你懂不懂 PagedAttention" |
| 2 | `GatewayState.h` 的 `pick_backend` | 改动小、逻辑清楚，能讲"负载感知" |
| 3 | `deploy/` 全部 | JD 关键词，照着跑一遍就会 |
| 4 | 分片 prefill 的 5 处代码 | 理解"为什么没收益"比会写更重要 |
| 5 | `failure_matrix` + soak | 可靠性叙事 |

# 四、当前已知局限（面试主动说）

1. 分片 prefill 无收益 —— 缺全局 batch 预算模型；
2. MySQL/Redis 单实例，无高可用；
3. 探针是 TCP，不是 HTTP 健康检查；
4. HPA 用 CPU，IO 密集服务更适合 QPS 指标；
5. 多级 KV、多机只有设计文档，没有代码。

## 7. 代码：trace_id 透传

| 文件 | 改动 |
|---|---|
| `include/Common/TraceId.h` | 生成 trace_id（毫秒时间戳 + 进程内序号），`Prefix`/`Strip` 工具 |
| `src/gateway_main.cpp` | 转发前把 `T<trace_id>|` 打到 payload 前缀 |
| `src/backend_main.cpp` | 收到后剥掉前缀，业务逻辑看到原始 payload |

**为什么不用帧头**：改帧格式会破坏兼容性，先放业务前缀；
**面试怎么说**：trace_id 从网关生成、随请求透传到后端，出问题能按 id 串起一条链路。
**已知局限**：还没有把它写进每一行日志，只是打通了传递链路。

## 8. 网关：客户端粘性路由（ConsistentHash 的实际使用方）

| 文件 | 改动 |
|---|---|
| `include/Common/ConsistentHash.h` | 一致性哈希环（虚拟节点） |
| `include/Gateway/GatewayState.h` | `pick_backend_for_client()`：按 clientId 选后端；后端集合变化时重建环 |
| `src/gateway_main.cpp` | 优先粘性选，目标不可用回退 least-inflight |

**为什么**：后端的幂等状态是按后端生效的，同一 client 在多后端间跳会重复受理；
粘性路由让重试尽量落回同一后端。

**为什么用一致性哈希**：后端增减只影响相邻一段客户端，不会全量重排（实测移除一个节点只迁移约 1/3）。

## 9. 删除了未接入的 RetryQueue

原先加过 `include/Runtime/RetryQueue.h`（at-least-once + 幂等 + 死信）和单测，但**没有任何消费者**——
接进主链路要改任务失败回调，风险高，评估后删除。设计思路保留在
`docs/failure_matrix.md`（重试与死信策略）里，需要时再实现。
