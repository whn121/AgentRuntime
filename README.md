# AgentRuntime

**LLM 推理任务运行时**

C++17 实现的推理任务运行时：在 Reactor 网络底座上构建 Gateway–Backend–Runtime 执行链路，处理并发连接、任务调度、模型 HTTP 调用，并在服务关闭或客户端断开时对在途任务做协作式取消。

> **命名说明**：这里的 "Agent" 指的是"为 Agent 类负载提供长任务执行与取消"，
> 项目本身不含 tool call、多轮规划、记忆等 Agent 语义；
> `LlamaClient` 只是一个 OpenAI 兼容的 HTTP 客户端。

## 当前复现口径（2026-11）

- 基线 200×60s：**≈2.9k QPS**，p50 68.3ms / p95 79.3ms / p99 81.4ms，0 失败
- 故障注入 kill 1/3 后端：**0 失败**，66 个明确错误帧（0.38‰）
- 停服：默认预停 2s + 1.5s deadline → **3.6s**；预停 0、2s deadline → 2.57s；FORCE 0.6s
- 幂等：同一 request_id 只执行一次（DB 一行、attempt=1）

> 下文 2512 QPS / 30 帧 1.9‰ 是早期一轮 100×20 的历史数据，保留用于对照。

## 代码来源与自主范围

网络底座继承自更早的 IM + AI 聊天服务 **EchoNet**，执行层与运行时能力在本项目中重写/新增。
下表把来源写清楚，避免把继承的部分当成从零实现：

| 模块 | 来源 | 本项目改动 |
|---|---|---|
| Reactor / epoll / Channel / EventLoop | EchoNet | 沿用量级不变，补了背压与写侧事件管理 |
| TCP 连接管理 / Buffer / 线程池 | EchoNet | 新增发送队列、高水位、优雅关闭 |
| 4 字节长度前缀协议 | EchoNet 骨架 | 新增 RUNTIME_TASK_REQ/RESP/FAILED 等类型 |
| `RuntimeEngine` / `Scheduler` / `Worker` | **本项目新增** | 有界队列、按客户端轮转、取消传播 |
| `TaskStore`（事务/幂等/异步落库/索引） | **本项目新增** | TryClaim 状态机、WriterLoop、cache-aside |
| `CancellationToken` / `cancelByClient` | **本项目新增** | 排队任务取消、在途任务 FORCE 中断 |
| 故障注入 / 压测脚本 / 实验文档 | **本项目新增** | kill 后端、EMFILE、停服时序 |

**边界**：网络底座是复用的，执行层、调度、存储、取消、部署是本项目新增的。

## 项目沿革

网络底座（Reactor / epoll / 连接管理 / 线程池 / 二进制协议 / Redis 服务发现 / 日志 / 指标）来自
作者更早的 IM + AI 聊天服务 **EchoNet**。本项目在此基础上重写执行层：

- 新增 `Runtime/`：`Scheduler`（按客户端轮转 + 单客户端配额）、`Worker`、`RuntimeEngine`、`LlamaClient`；
- 新增 `backend_main`，把"网关 → 后端 → 运行时 → 模型服务"串成可运行链路；
- 改造 `Connection` 的关闭状态机：统一 `closeCallbackPending_` 认领入口、`cancelHook_` 恰好一次、
  用不可变 `clientId_` 替代 `finishClose` 之后的 `afd_`；
- 新增协作式取消、三级发送背压、9 个运行时指标。

**网关与运行时是本项目新写的，网络底座是复用的。** 讲架构时先把这个区分说清楚，避免把 Reactor 说成
为这个项目从零写的。

## 部署与路由

- **客户端粘性路由**：网关按 `clientId` 做一致性哈希选后端（`include/Common/ConsistentHash.h`），
  后端集合变化时重建哈希环；移除一个节点仅迁移约 **1/3** 客户端（实测 63/200）。
  目标后端不可用时回退 least-inflight。
- **容器化**：`deploy/` 下有 gateway / backend 的 Dockerfile 与 compose；
  `deploy/k8s/` 是 Deployment / Service / 探针 / HPA 清单，本地用 k3d 跑过**三副本 7/7 Running**。
- **真实踩过的坑**：sandbox 镜像拉不到、多副本注册 key 冲突、liveness 误杀启动中的容器、
  owner key 共享。现象 / 根因 / 修法见 [docs/k8s_deploy_log.md](docs/k8s_deploy_log.md)。

## 一键启动（两个项目 + 完整链路）

```bash
./scripts/start_all.sh          # 起 Redis / 推理服务 / backend / gateway，并自测
./scripts/start_all.sh --stop   # 全部停止
```

需要 `~/AgentInferKV2` 已构建（脚本会自动构建缺失的部分）。
端口被占用时可覆盖：

```bash
KV_PORT=18091 BE_PORT=19001 GW_PORT=18085 ./scripts/start_all.sh
```

自测输出：`agent:24 层 2 头 64 维 fp16 每 token 多少字节` → `12288 B/token`。

## 跨服务：执行 Agent 任务

`input` 以 `agent:` 开头时，后端跑工具循环（最多 3 轮），通过 HTTP 调用推理服务
（默认 `127.0.0.1:18081/v1/chat/completions`，可用 `--llm-endpoint` 覆盖）。

```bash
./build/AgentRuntimeBackend --port=9001 --llm-endpoint="http://127.0.0.1:18081/v1/chat/completions"
```

实测：`agent:24 层 2 头 64 维 fp16 每 token 多少字节` → `12288 B/token`。
细节见 [docs/agent_integration.md](docs/agent_integration.md)。

## 核心特性

- **网络层**：Reactor + epoll + eventfd + timerfd，IO/Worker 两级线程池，主 EventLoop 负责 accept，多个子 EventLoop 各自绑定线程，`runInLoop` 保证跨线程投递时的线程归属。
- **网关**：Redis 服务注册发现（TTL 10s，心跳 3s），轮询负载均衡，请求 ID 重写 + pending 表关联，心跳与健康检查，超时清理。
- **调度**：`Scheduler` 按客户端轮转 + 单客户端配额 256，避免一个连接独占队列；`RuntimeEngine` 有界待调度队列（默认 1024）。
- **取消**：`RuntimeEngine::stop()` 通过 `CancellationToken` 传播至 `LlamaClient`，基于 libcurl `XFERINFOFUNCTION` **周期性**检查。实测取消等待稳定在 **约 0.56s**（libcurl 进度回调周期约 0.5s），因此 2s deadline 的停服实测 **2.57s = 2s + 0.56s**；取消延迟本身不随 deadline 变。客户端断开时，**所有关闭路径**（`close()` / 读错误 / 写错误 / 协议错误 / `forceCloseOnLoopStop`）统一在 `handleClose` 的 CAS 成功后通过 `notifyCancelOnce()` 触发一次 `cancelHook_`，使用不可变的 `clientId_`（构造时的 fd），不依赖 `finishClose` 之后的 `afd_`。
- **存储子系统补强（会话/事务/索引/缓存/幂等）**：把"落库"升级成能讲 DB 深度的子系统
  - **会话表 + 事务**：`agent_session.task_count` 与任务插入在**同一事务**（`TryClaim`），
    避免"任务存在但计数丢失"；不需要分布式事务，因为两表同库。
  - **索引实验**（`tools/index_bench.cpp`）：10 万行下 `WHERE client_id=? AND created_at>?`，
    EXPLAIN 扫描行数 **100000 → 1**，查询耗时 **9.85ms → 0.117ms（-98.8%）**。
  - **缓存一致性**：cache-aside——先更库、再删缓存；未命中回填 TTL 60s，
    **空结果也缓存**（TTL 10s）防穿透。早期实测同一 id 二次查询 **1.06ms → 0.28ms**（本次未重跑）。
  - **幂等（状态机版）**：`--db-dedup` 提交前 `TryClaim`（唯一键占位 + 状态机，业务线程 ~0.2ms）：
    首次 → 执行；`Pending/Running` → `TASK_PROCESSING`；`Succeeded` → **直接返回已有结果**；
    `Failed` 且 `attempt < 3` → 原子改回 Pending、`attempt+1` 重试；`attempt >= 3` → `RETRY_EXCEEDED`。
    执行前 `MarkRunning` 用 `UPDATE ... WHERE status=0` 原子领取，防止两个线程同时执行。
    实测：重复提交返回同一结果、DB 只有一行且 `attempt=1`、会话计数只 +1；重试上限用例通过。
  - **跨网关幂等（稳定 new_id）**：网关按 `(clientId, original_id)` 在 60s TTL 内复用同一个 `new_id`，
    这样客户端重试传到后端的幂等键不变。实测同一连接重复提交只执行一次（DB 一行、attempt=1）。
    **边界**：`clientId` 是连接级身份，跨重连会变；跨重连幂等需要协议里有稳定客户端标识（当前没有）。
  - **进度语义（明确边界）**：持久化只保证"任务级状态"，不保证"任务内部多步操作的原子性"。
    模型调用不可续跑，重试 = 从头重放；若任务含业务副作用，必须由业务侧提供幂等接口（或事务/Saga）。

- **任务持久化（MySQL，可选）**：Agent 任务可能跑几十秒，客户端断开后结果就丢了。
  现在终态（成功/失败/取消）异步落到 `agent_task` 表，客户端重连后可按 `request_id` 查结果（幂等）。
  - **表**：`PRIMARY KEY(request_id)` 做幂等键，`KEY idx_client_time(client_id, created_at)` 支撑"查我的历史"；
  - **异步写**：引擎线程只入队（`TaskStore::SubmitTerminal`），写库由独立写线程做，**不拖慢任务完成通知**；
    队列上限 4096，满了丢弃并计数——DB 是旁路，不能反过来打挂主链路；
  - **降级**：`--mysql-host` 为空或连不上就打印一行、关闭该能力，服务照常启动；
  - **语义**：取消只作用于**待调度**任务，运行中的不打断，所以断开后排队任务落 `status=4 CANCELLED`；
  - **查询鉴权（可选 `--query-secret`）**：提交时返回**受理回执** `TASK_ACCEPTED`，带
    `token = HMAC-SHA256(secret, "query:"+request_id)` 前 16 字节；查询必须带 token，
    否则 `FORBIDDEN`（且不区分"不存在"，避免探测）。
    为什么要有回执：客户端可能在任务完成前断线——没有回执就拿不到令牌，之后查不了自己的结果。
    HMAC 的好处是**无状态**：服务端不存 token 表，验签时重算一次即可。
  - **work 池不再透传**：签名/验签与查询都在业务线程做（IO 线程只搬字节），
    这也补上了"业务线程池在主路径上接近透传"这个短板。
  - **验证**：`tests/e2e_persist.py` 覆盖两种模式——启用鉴权 7 个用例
    （回执令牌/重连查询/取消可查/无令牌/错令牌/跨请求令牌/不存在 id），
    未启用鉴权 4 个用例（向后兼容，返回 NOT_FOUND）。

- **查询令牌绑定客户端 id（跨网关修复）**：网关转发任务时在 payload 前加 `o:<original_id>|`，
  后端用它做幂等键（`agent_task.request_id`）和 `HMAC(secret, "query:"+id)`；
  帧头 id 仍用网关的 new_id 做回包路由。这样**跨重连、跨网关重启**都能验签与查库。
- **受理回执不算终态**：网关收到 `TASK_ACCEPTED` 时**不删除** pending，否则后续终态响应会变成
  "unknown id" 被丢掉（实测：开启 `--query-secret` 后第一个响应是回执，第二个是结果）。
- **服务发现兜底（Redis 不可用不摘后端）**：
  - Redis 连接失败/命令失败时**保留上一份快照**，不清空；
  - Redis 数据丢失（重启后空列表）时，连续 3 次空快照（约 6s）才真正清空，避免误删；
  - 支持 `--static-backends=host:port,...` 作为启动兜底。
  实测：停掉 Redis、以及重启成空库后，网关仍能把请求路由到已有后端。
- **准入限流**：每连接令牌桶（容量 200、补充 100/s），超限直接回 `RUNTIME_TASK_FAILED + "RATE_LIMITED"`。限流点在**业务线程**的 handler 里，不占 IO 线程、也不占 `RuntimeEngine` 队列。用令牌桶而不是固定窗口，是为了避免窗口交界处放过 2N 个请求。
- **关闭路径**：统一 `closeCallbackPending_` 认领入口，停服时连接清理恰好一次；`EventLoop` 退出时对残余连接强制关闭兜底；对单连接回调异常隔离，防止 `bad_alloc` 拖垮进程。两种模式：`GRACEFUL` = **drain + deadline**（先不取消，等任务自然完成，超 deadline 才取消剩余），`FORCE` = 立刻取消 + 清空 pending。停服前先做 **pre-stop 摘流量**：删除 Redis 租约并等待 `--deregister-wait-ms`（默认 2000）让网关刷新，再进入 drain——否则网关在租约过期前仍会把新请求路由到正在退出的节点（实测租约 0.2s 内删除，进程继续 drain）。
- **连接数上限（`--max-connections`，默认 4096）**：在 IO loop 线程内判断，超过直接关闭新 fd，
  不等 EMFILE 才崩；计数随连接生命周期增减，不会泄漏。
- **孤儿任务回收（`--task-timeout-sec` 默认 1800，`--task-reap-interval-sec` 默认 60）**：
  写线程周期性把 `Pending/Running` 超过 timeout 未更新的行标为 `Failed/TASK_TIMEOUT`，
  避免进程崩溃后 DB 里永久残留。timeout 必须大于最长任务耗时。
- **可观测性**：新增 9 个运行时指标（队列深度、拒绝原因、活跃任务数、发送队列峰值），叠加原有连接/请求/字节计数器和 Connection 构造/析构计数；发送侧软背压 8MB/2MB 双水位，64MB 硬水位兜底。

## 实测数据（`bench/`，2026-11-07）

WSL2 / Ubuntu 24.04 / GCC 13.3 / Release，1 Gateway + 3 Backend + 多线程假模型（5ms）：

| 项 | 结果 |
|---|---|
| 吞吐（200 连接 × 60s，8 engine worker） | **≈2.9k QPS**，p50 68.3ms / p95 79.3ms / p99 81.4ms，0 失败 |
| 引擎扩容线性度 | 2→4 worker：**1025 → 2053 QPS（2.0×）**；8 之后饱和于 ~2400 |
| 故障注入（kill 1/3 后端） | **0 请求失败**，66 个错误帧（0.38‰），p99 无劣化 |
| 停服（20 次，模型卡死 300s） | 默认预停 2s + deadline 1.5s → **median 3.6s**；预停 0、deadline 2s → 2.57s；FORCE → 0.6s |
| 背压（只发不收） | 125k 请求 / 约 128MB 未读响应后连接被断开，进程存活 |

完整方法与边界见 `bench/REPORT.md`；复现见 `./bench/run_bench.sh`。

## 架构

```
Client ──TCP──▶ Gateway ──TCP──▶ Backend ──▶ RuntimeEngine
                  │                 │              ├── Scheduler (轮转 + 配额)
                  │                 │              ├── Worker  (状态机 + 取消)
                  │                 │              └── LlamaClient (HTTP + 进度回调)
                  │                 │
                  │                 └── Reactor 网络底座（Reactor / epoll）
                  └── Redis 服务发现 + 请求关联 + 健康检查
```

## 关键技术点

| 问题 | 方案 |
|---|---|
| 一个连接独占调度队列 | `Scheduler` 按客户端轮转取出，单客户端配额 256 |
| 服务关闭时阻塞 120s | deadline 兜底 + 进度回调取消；取消等待约 0.56s，2s deadline 总停服 2.57s |
| 客户端断开后 pending 任务继续跑 | 所有关闭路径统一在 `handleClose` 中 `notifyCancelOnce()`，用不可变 `clientId_`；`RuntimeEngine::cancelByClient` 标记 `CLIENT_DISCONNECTED` |
| 关闭路径的重复清理 / 悬挂 | `finalizeCloseIfPending` 单一认领入口 + `EventLoop` 退出兜底 |
| 单连接回调异常拖垮进程 | `EventLoop::loop` 内 `handleEvent` 加 try/catch，异常连接走 `close()` |
| 发送队列无界增长 | 8MB 软水位暂停读取，2MB 恢复；64MB 硬断开止损 |
| 队列满时静默失败 | 分三层指标：单连接配额、全局 RuntimeEngine 上限、任务提交失败 |

## 构建

依赖：CMake ≥ 3.10、GCC 13、libcurl、hiredis、nlohmann/json。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

产物：`build/AgentRuntimeGateway`、`build/AgentRuntimeBackend`。

### 用 Sanitizer 构建

```bash
# ASan + UBSan：查内存越界和未定义行为
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure

# TSan：查数据竞争（本项目的卖点是并发与关闭路径，改完并发相关代码必须跑这个）
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON
cmake --build build-tsan -j && ctest --test-dir build-tsan --output-on-failure
```

> ASan 不查数据竞争。早期版本只跑了 ASan/UBSan，所以"没有 race"这个结论一直缺证据；
> 现在有 `-DENABLE_TSAN=ON` 这个开关，TSan 与 ASan 不能同时开。
>
> **TSan 在这台机器上必须先关掉 ASLR**：直接跑会有 11 个用例报
> `FATAL: ThreadSanitizer: unexpected memory mapping 0x...`，这是新内核 ASLR 与 TSan
> shadow 内存冲突，**不是数据竞争**。用 `setarch $(uname -m) -R ctest ...` 包一层即可，
> 关掉 ASLR 后 13/13 全过、零 race 报告。

## 运行

```bash
# 依赖：Redis 在本地 6379
redis-server --daemonize yes

# 启动 Backend（监听 9001，需先有兼容 OpenAI Chat Completions 的服务在 8081）
./build/AgentRuntimeBackend &

# 启动 Gateway（监听 8080）
./build/AgentRuntimeGateway &
```

配置参数（`--help` 查看完整列表）：

```
--port=N          listen port (default 8080)
--io=N            IO threads (default 8)
--work=N          worker threads (default 4)
--bind-host=HOST  address registered to Redis (default 127.0.0.1)
--redis-host=HOST Redis host (default 127.0.0.1)
--redis-port=N    Redis port (default 6379)
```

协议：`| 4B 长度(net) | 2B 类型 | 4B 请求ID | 变长 payload |`，类型 `0x04` 为 `RUNTIME_TASK_REQ`，`0x05` 为 `RUNTIME_TASK_RESP`，`0x06` 为 `RUNTIME_TASK_FAILED`。

## 测试与验证

```bash
# Release
ctest --test-dir build --output-on-failure

# ASan + UBSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure
```

**结果**：13 个 CTest——Release 13/13、ASan+UBSan 13/13（实测）；TSan 需 `setarch -R` 单独跑（
见上）；Release 0 error、0 warning。端到端链路与四个故障场景实测输出归档在 `results/`：

- `e2e_success.txt` —— Gateway → Backend → RuntimeEngine → 假 Qwen → 客户端，`type=5` 正常返回；
- `cancel_latency.txt` —— 关闭时取消在途模型调用：2s deadline 实测 **median 2.57s**（2s + 0.56s 回调等待）；FORCE 0.6s；
- `queue_overflow.txt` —— 队列满载时部分请求返回 `TASK_SUBMISSION_FAILED`，4 个槽位内正常执行；
- `client_disconnect.txt` —— 客户端发送后立即断开，后续请求正常，服务不崩。

测试按四条主张组织（11 个）：

| 主张 | 测试 |
|---|---|
| **状态不能跳步** | `test_task_model`（状态机非法转换）、`test_worker`（执行失败必标终态）、`test_runtime_engine`（提交/完成/拒绝） |
| **调度要公平** | `test_scheduler`（FIFO + 配额）、`test_scheduler_fairness`（轮转不饿死） |
| **取消与关闭不能漏** | `test_runtime_cancel`（令牌传播到执行层）、`test_cancel_by_client_e2e`（断开→取消整条链）、`test_close_drain`（排空 + 构造==析构 + cancelHook 恰好一次）、`test_stop_escalation`（幂等、FORCE 升级、不自 join） |
| **边界要拒得住** | `test_protocol`（半包不消费、粘包、body_len 上/下限）、`test_token_bucket`（突发/补充/时间回退/reset） |
| **凭据要验得住** | `test_hmac`（SHA-256 标准向量、RFC 4231 用例 1/2、令牌稳定性、篡改必失败、常数时间比较） |

> **所有测试目标都加了 `-UNDEBUG`。** 这些测试大量使用 `assert`，而 `CMAKE_BUILD_TYPE=Release`
> 会带 `-DNDEBUG` 把断言整体编译掉，测试就变成"永远通过"。这个问题是在 2026-11-01 的修复里发现的，
> 意味着之前 README 里"Release 构建全部通过"那句话的含金量要打折。

性能数字均为单次观测，环境为 WSL2 + 本地回环，不代表生产规模。

## 设计取舍与已知边界

- **限流的公平性**：全局桶只封总量、不保证公平（一个客户端能吃光额度）；
  按身份（API key）限流未做，因为协议里没有身份字段。
- **`clientId` 是逻辑身份**：进程内单调递增，**不是 fd**。fd 会被内核复用，
  用它当身份时"取消旧连接任务"可能误伤新连接；改逻辑 id 后这个隐患消失
  （改之前 `test_cancel_by_client_e2e` 恰好靠"fd == clientId"工作，改完立刻暴露）。
- **网关切分探活与客户端心跳靠 id**：探活用保留 id 段（`0xF0000000` 起）+ 登记表，
  不再用"消息类型"猜来源——类型只表示语义，不表示来源。
- **EMFILE 退避是非阻塞的**：批量丢弃 64 个 + 一次性 timerfd 退避 100ms，
  不在 IO 线程里 sleep。

1. **`stop(GRACEFUL)` = drain + deadline；`stop(FORCE)` = 立刻取消 + 清空 pending**
   GRACEFUL 先不取消在途任务，等"在途 + 排队"自然完成，最多等 `--shutdown-deadline-ms`；
   超时才取消剩余在途、把 pending 标失败。FORCE 立刻取消，不等。
   实测：正常模型 5ms 关完；卡死模型 deadline=2s → **2.57s**（2s + 0.56s 收尾）。
   那 0.56s 不是 deadline 的一部分，而是**等 worker 从同步 curl 退出**——取消是协作式的，
   worker 只在 libcurl 进度回调里检查令牌，平均要等半个回调周期；2s 和 10s 两组都多 0.56s，
   说明它是固定收尾成本。停服前先摘服务发现（pre-stop），避免网关继续把新请求路由到正在退出的节点。

2. **`ClientId` 使用 fd，依赖“任务终态后 `eraseTerminal` 立即移除”**
   当前流程下 fd 复用时旧任务已清理，不会混排。若未来引入长生命周期任务或任务取消，需要替换为不依赖 fd 的唯一 ID。`Connection` 内部使用不可变的 `clientId_`（构造时的 fd），`cancelHook_` 传的是这个值，不受 `finishClose` 之后 `afd_ = -1` 的影响。

3. **`Worker::execute` 的 REJECTED 路径任务可能泄漏在 `Scheduler::tasks_`**
   `task->succeed` 失败时返回 `REJECTED`，但状态仍是 `RUNNING`，`eraseTerminal` 只删终态。理论上不会触发，但状态机边界未覆盖。

4. **关闭期间客户端无法区分“服务关闭”和“服务故障”**
   统一拒绝语义（发 `ERROR_RESP` 再关）推迟。需要“关闭前发送最后一帧”的机制，涉及 `handleClose` 和 `sendQueue_` 的交互。

5. **取消在真实网络阻塞场景的边界未做完整实测**
   只测了“服务端接受连接但永不响应”场景。TLS 握手、DNS 解析卡住等路径的取消耗时取决于 libcurl 内部行为，0.56s 是回调周期下限，不能外推。

6. **所有关闭路径统一在 `handleClose` 中触发一次 `cancelHook_`**
   `handleClose` 的 CAS 成功后调用 `notifyCancelOnce()`，用不可变的 `clientId_`（构造时的 fd）而非 `afd_`——`finishClose` 之后 `afd_` 已被置 -1。`cancelHookCalled_` 的 CAS 保证只调一次。`close()` 本身不再调 `cancelHook_`，因为此时 `state_` 还是 `Connected`，`completion` 回调里 `sendResponse` 会发出无效的 `CLIENT_DISCONNECTED` 响应。`forceCloseOnLoopStop()` 也单独调用 `notifyCancelOnce()`——这条路径不经过 `handleClose`，但需要统一取消语义。

7. **未实现**：TLS、跨网关高可用、跨节点任务调度、推理引擎内部优化（CUDA / 算子 / 批处理）。

## 修复记录（2026-11-01）

### 1. `stop()` 用 `std::call_once` 包住整个关闭流程

- **问题**：第一个调用者的 `ShutdownMode` 决定了之后所有的行为——先 `stop(GRACEFUL)` 成功，
  后面的 `stop(FORCE)` 就是空操作，无法升级；如果在 worker 线程里调 `stop()`（例如
  completion 回调里），会对自身 `join()`，抛出的 `std::system_error` 被外层的
  `catch (...) {}` 吞掉，关闭流程悄悄中断；关闭标志和"只 join 一次"绑在一起，
  可重入性完全靠 `call_once` 兜底。
- **修复**：
  1. 把流程拆成两段——"置 `stopping_` + 取消令牌 + FORCE 排空（`forceDrained_` 保证只做一次）"
     和"join（`joinMutex_` + `joined_` 保护，只做一次）"；
  2. `stop()` 可重复调用、`FORCE` 可以在 `GRACEFUL` 之后升级；
  3. 新增 `isWorkerThread()`：在 worker 线程里调用时只发信号直接返回，`join` 交给析构函数，
     避免自 join。
- **回归测试**：`tests/test_stop_escalation.cpp`（重复 stop 不崩不挂；FORCE 后每个 completion
  恰好回调一次；completion 里调 stop 不死锁）。

### 2. Release 构建下测试断言被编译掉

- **问题**：测试大量使用 `assert()`，而 `-DCMAKE_BUILD_TYPE=Release` 会带 `-DNDEBUG`，
  断言整体消失，CTest 恒绿。
- **修复**：CMake 里给所有测试目标统一加 `-UNDEBUG`。
- **影响**：README 里"Release 构建全部通过"这句话从此才有意义；修复前只能说"Release 下能跑通"。

### 3. 仓库卫生

- 删除 5MB 的 `echonet.log`、`agentruntime.log`、`tests/__pycache__/`（这些本来就在
  `.gitignore` 里，但一直躺在工作区）。
- 顺手核对了编码：`results/*.txt` 和 git commit message **都是合法 UTF-8**，
  之前看到的"乱码"是用 Windows PowerShell 5.1 的默认 ANSI 编码去读造成假象，不是仓库问题。

### 4. 文档与代码对齐

- README 的产物名还停留在 `EchoNetGateway` / `EchoNetBackend`，CMake 目标早已改成
  `AgentRuntimeGateway` / `AgentRuntimeBackend`；
- 测试数量 14 → 15；
- 补充"项目沿革"与"这不是 Agent 框架"两段说明。

### 5. e2e 断言写死了调度时序

- **问题**：`test_cancel_by_client_e2e` 断言 `succeeded == 1 && cancelled == 5`。但"断开
  的一瞬间第 2 个任务有没有被 worker 取走"取决于调度时序——实测同一份代码重复 20 次，
  5 次是 1 成功 5 取消、15 次是 2 成功 4 取消。`-UNDEBUG` 加上之后（见第 2 条）这条断言
  才真正执行，于是 Release 下必挂。
- **修复**：改成断言"守恒"——每个任务要么成功、要么被取消，不能丢、不能重复：
  `succeeded >= 1 && cancelled >= 1 && succeeded + cancelled == 6`。
- **顺带说明**：这不是产品 bug。把断言换成打印后，`succeeded + cancelled` 恒为 6，
  说明取消链路没有丢任务。修完 Release 13/13。

### 6. `read()` 返回值告警

- **问题**：`EventLoop.cpp` 的 eventfd 唤醒分支调 `read()` 时没检查返回值，GCC 13 默认
  开 `-Wunused-result`，Release 构建有 1 条告警。
- **修复**：显式接住返回值并 `(void)` 掉，说明"eventfd 读失败不影响后面取任务"。
  现在 Release 0 warning。

### 7. TSan 已实跑

- **结果**：`-DENABLE_TSAN=ON` 构建成功，`setarch $(uname -m) -R ctest` 下 13/13 通过，
  **没有任何 data race 报告**。
- **注意**：不关 ASLR 会有 11 个用例报 `unexpected memory mapping`，那是内核/Tsan 的
  环境问题，不要误判成代码有竞争。

### 仍然没做的

- **`LlamaClient` 的真实阻塞路径只测了一种**：只测了"服务端接受连接但永不响应"，
  TLS 握手、DNS 解析卡住时 `0.56s` 不能外推。
- **跨网关高可用、TLS、跨节点调度**：没做。
- **没有长时间稳定性测试**：压测最长 60 秒（`bench/REPORT.md`），没有小时级/天级的 soak 测试，内存是否线性增长没有观测。

## 技术栈

C++17 · Linux · epoll · eventfd · timerfd · libcurl · hiredis · nlohmann/json · CMake · Redis

## 目录结构

```
include/         公共头文件（Net / Reactor / ThreadPool / Protocol / Runtime / Gateway / Metrics）
src/             实现
  backend_main.cpp   Backend 入口（RuntimeEngine 承载）
  gateway_main.cpp   Gateway 入口（服务发现 + 转发）
tests/           CTest 单元与集成测试
results/         端到端与故障场景的实测输出归档
```