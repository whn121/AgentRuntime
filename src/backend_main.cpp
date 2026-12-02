#include "Common/Config.h"
#include "Common/TraceId.h"
#include "DB/RedisPool.h"
#include "DB/MySQLPool.h"
#include "Runtime/TaskStore.h"
#include "Crypto/HmacSha256.h"
#include "Net/Connection.h"
#include "Protocol/MyProtocol.h"
#include "Reactor/Channel.h"
#include "Server/Server.h"
#include "Runtime/AgentLoop.h"
#include "Runtime/RuntimeEngine.h"
#include "Logger/AsyncLogger.h"
#include "Runtime/LlamaClient.h"
#include "Metrics/Metrics.h"

#include <any>
#include <memory>
#include <string>
#include <any>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace 
{
    // 地址值必须保持 IPv4:port；所有权令牌放在服务发现命名空间之外。
    class BackendRegistration 
    {
    public:
        explicit BackendRegistration(uint16_t port)
            : pool_(Config::instance().redis_host, Config::instance().redis_port, 1),
            // 注册 key 必须唯一：只用端口的话，K8s 多副本（同端口不同 Pod）会互相覆盖。
            // 用 bind_host + port 做唯一标识（bind_host 在 K8s 里是 Pod IP）。
            key_("services:backend_service:" + Config::instance().bind_host + "-" + std::to_string(port)),
            // owner key 也必须按实例唯一：只用端口会让多副本共享同一个 owner，
            // 互相判定"被他人占用"而永远注册失败。
            owner_key_("backend:owners:" + Config::instance().bind_host + "-" + std::to_string(port)),
            address_(Config::instance().bind_host + ":" + std::to_string(port))
        {
            // token 由地址派生：同一 (host,port) 的进程重启后 token 不变，
            // 避免"自己的旧租约还没过期、被自己当成他人"的伪冲突。
            token_ = std::to_string(std::hash<std::string>{}(address_));
        }

        void start()
        {
            // 注册可能撞上"自己上一次启动留下的 key"（TTL 10s 未过期，token 已不同）。
            // 直接退出会导致 CrashLoop；这里重试，等旧 key 过期后自然成功。
            bool registered_ok = false;
            for (int attempt = 0; attempt < 15; ++attempt)
            {
                if (renew()) { registered_ok = true; break; }
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
            if (!registered_ok) throw std::runtime_error("Backend Redis registration failed: " + key_);
            registered_ = true;
            std::cerr << "[Backend] registered " << key_ << "=" << address_ << " (TTL 10s, renewal 3s)\n";
            thread_ = std::thread([this] 
            {
                std::unique_lock<std::mutex> lock(mutex_);
                while (!cv_.wait_for(lock, std::chrono::seconds(3), [this] { return stop_; })) 
                {
                    lock.unlock();
                    try 
                    {
                        if (!renew())
                            std::cerr << "[Backend] lease renewal failed; retrying in 3s (TTL bounds stale registration)\n";
                    } 
                    catch (const std::exception& e) 
                    {
                        std::cerr << "[Backend] lease renewal exception: " << e.what() << "; retrying in 3s\n";
                    }
                    lock.lock();
                }
            });
        }

        ~BackendRegistration()
        {
            Deregister();
        }

        // 主动注销：停续租 + Lua 校验 owner 后删除租约。
        // 幂等：重复调用直接返回。
        void Deregister()
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stop_ = true;
            }
            cv_.notify_all();
            if (thread_.joinable()) thread_.join();
            if (!registered_) return;
            registered_ = false;
            // 必须先停止续租，再以原子比较删除保护后来启动的同名实例。
            try 
            {
                const char* script =
                    "if redis.call('GET',KEYS[2]) ~= ARGV[1] then return 0 end "
                    "if redis.call('GET',KEYS[1]) == ARGV[2] then redis.call('DEL',KEYS[1]) end "
                    "redis.call('DEL',KEYS[2]); return 1";
                const auto result = execute(script);
                if (result == 1) std::cerr << "[Backend] registration removed\n";
                else if (result == 0) std::cerr << "[Backend] registration ownership changed; not deleting\n";
            } 
            catch (const std::exception& e) 
            {
                std::cerr << "[Backend] registration cleanup failed: " << e.what() << '\n';
            }
        }

    private:
        long long execute(const char* script)
        {
            // getConnection() 返回的 shared_ptr 自动归还连接，不手动 release。
            auto conn = pool_.getConnection();
            if (!conn) 
            {
                std::cerr << "[Backend] Redis connection unavailable\n";
                return -1;
            }
            std::unique_ptr<redisReply, decltype(&freeReplyObject)> reply(
                static_cast<redisReply*>(redisCommand(conn.get(), "EVAL %s 2 %s %s %s %s",
                script, key_.c_str(), owner_key_.c_str(), token_.c_str(), address_.c_str())),
                freeReplyObject);
            if (!reply || reply->type != REDIS_REPLY_INTEGER) 
            {
                std::cerr << "[Backend] Redis registration command failed: " << (reply && reply->str ? reply->str : conn->errstr) << '\n';
                return -1;
            }
            return reply->integer;
        }

        bool renew()
        {
            // Lua 原子校验所有权并用 SET EX 写入，两个键具有同样的有效期。
            // Redis 重启或租约过期后可重注册，但绝不覆盖其他实例的租约。
            const char* script =
                "local owner=redis.call('GET',KEYS[2]); "
                "if owner and owner ~= ARGV[1] then return 0 end "
                "local addr=redis.call('GET',KEYS[1]); "
                "if not owner and addr then return 0 end "
                "if owner and addr and addr ~= ARGV[2] then return 0 end "
                "redis.call('SET',KEYS[1],ARGV[2],'EX',10); "
                "redis.call('SET',KEYS[2],ARGV[1],'EX',10); return 1";
            const auto result = execute(script);
            if (result == 0) std::cerr << "[Backend] registration ownership conflict: " << key_ << '\n';
            return result == 1;
        }

        RedisPool pool_;
        std::string key_, owner_key_, address_, token_;
        std::mutex mutex_;
        std::condition_variable cv_;
        bool stop_{false};
        bool registered_{false};
        std::thread thread_;
    };
}

int main(int argc, char* argv[]) try
{
    auto& config = Config::instance();
    config.port = 9001;
    config.parseArgs(argc, argv);

    // ── 任务持久化（可选旁路）──
    // 设计原则：DB 不在主链路的关键路径上，也不该成为启动前提。
    // 连不上就打印一行日志、关闭该能力，服务照常启动。
    std::shared_ptr<db::MySQLPool> mysql_pool;
    std::shared_ptr<store::TaskStore> task_store;
    if (!config.mysql_host.empty())
    {
        mysql_pool = std::make_shared<db::MySQLPool>(config.mysql_host, config.mysql_port,
            config.mysql_user, config.mysql_password, config.mysql_db, 2);

        if (!mysql_pool->Valid())
        {
            std::cerr << "[Backend] task persistence disabled: " << mysql_pool->Error() << '\n';
            mysql_pool.reset();
        }
        else
        {
            // 任务状态缓存（cache-aside）复用 Redis：先更库、再删缓存
            auto redis_pool = std::make_shared<RedisPool>(config.redis_host, config.redis_port, 2);
            task_store = std::make_shared<store::TaskStore>(mysql_pool, redis_pool,
                config.task_timeout_sec, config.task_reap_interval_sec);
            if (!task_store->Ready())
            {
                std::cerr << "[Backend] task persistence disabled: " << task_store->Error() << '\n';
                task_store.reset();
            }
            else
            {
                std::cerr << "[Backend] task persistence enabled: " << config.mysql_host << ':'
                          << config.mysql_port << '/' << config.mysql_db
                          << " (async write + idempotent query)\n";
            }
        }
    }

    // LLM 服务地址：默认指向本机推理服务；配置后以 "agent:" 开头的任务走工具循环。
    auto llamaClient = std::make_shared<runtime::LlamaClient>(config.llm_endpoint);
    std::cerr << "[Backend] llm endpoint: " << config.llm_endpoint << "\n";

    runtime::RuntimeEngine runtimeEngine([llamaClient]
        (const std::string& input, const runtime::CancellationToken& token) -> std::string
    {
        // agent: 前缀 -> 工具循环；否则维持原样（单次补全）
        static const std::string kPrefix = "agent:";
        if (input.rfind(kPrefix, 0) == 0)
        {
            const std::string question = input.substr(kPrefix.size());
            std::string answer = runtime::RunAgentLoop(*llamaClient, question, token);
            if (answer.empty() && token.cancelled()) return std::string();   // 被取消
            if (answer.empty()) throw std::runtime_error("AGENT_LOOP_NO_ANSWER");
            return answer;
        }
        return llamaClient->complete(input, token);
    },
    static_cast<std::size_t>(config.engine_workers),   // --engine-workers，压测时用来定位瓶颈
    1024     // 最多排队等待的任务数
    );
    Server server;
        server.setcreator([&runtimeEngine](int fd, EventLoop* loop) 
    {
        // 后端**不限流**（容量传 0 → allowRequest() 恒 true）：
        // 它看到的连接是网关的复用连接，一条连接承载所有客户端流量，
        // 按连接限流会把整片流量误判成单客户端超速。
        // 客户端准入限流只在网关按真实客户端连接做（见 gateway_main.cpp）。
        auto conn = std::make_shared<Connection>(fd, std::make_unique<Channel>(fd), loop,
            std::make_unique<MyProtocol>(),
            0.0,   // rate_capacity：0 = 关闭
            0.0);  // rate_refill_per_sec

        // 连接关闭时通知 RuntimeEngine 取消该 clientId 的待调度任务。
        // clientId 是连接自己的逻辑标识（单调递增），不是 fd——fd 会被内核复用。
        conn->setCancelHook([&runtimeEngine](std::uint64_t clientId)
        {
            runtimeEngine.cancelByClient(clientId);
        });

        return conn;
    });

    // 停服时先用它摘掉服务发现，让网关停止转发（pre-stop 语义）
    std::function<void()> deregister_hook;

    server.setBeforeIoShutdownCallback([&runtimeEngine, &config, &deregister_hook, task_store]() 
    {
        // 先摘流量：删租约 → 网关 2s 刷新后不再转发到本节点
        if (deregister_hook) deregister_hook();
        if (config.deregister_wait_ms > 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(config.deregister_wait_ms));
        }

        // 停服模式由 --shutdown-mode 决定：
        //   graceful（默认）= drain + deadline：先不取消，等任务自然完成；
        //                    超过 --shutdown-deadline-ms 才取消剩余、标失败。
        //   force          = 立刻取消 + 丢弃 pending，秒级退出。
        const auto mode = (config.shutdown_mode == "force")
            ? runtime::RuntimeEngine::ShutdownMode::FORCE
            : runtime::RuntimeEngine::ShutdownMode::GRACEFUL;

        runtimeEngine.stop(mode, std::chrono::milliseconds(config.shutdown_deadline_ms));

    // 停机时把落库侧统计打出来：写成功/失败、缓存命中情况。
    // 这些计数平时不参与决策，只在收尾时用于观察——所以不在热路径上。
    if (task_store)
    {
        std::cerr << "[Backend] taskstore stats: written=" << task_store->Written()
                  << " failed_writes=" << task_store->FailedWrites()
                  << " cache_hits=" << task_store->CacheHits()
                  << " cache_misses=" << task_store->CacheMisses() << '\n';
    }
    });

    server.setBusinessHandler([&runtimeEngine, task_store, &config](std::shared_ptr<Connection> conn, const std::any& message) 
    {
        try
        {
            auto request = std::any_cast<MyMessage>(message);
            uint64_t trace_id = 0;
            // 去掉网关打的 "T<id>|" 前缀；后续业务逻辑看到的仍是原始 payload
            (void)trace::Strip(request.payload_, trace_id);
            
            if (request.type_ == MyType::HEARTBEAT_REQ)
            {
                // 序列化在业务线程完成，IO 线程只负责搬字节（见 Connection::sendRaw）
                conn->sendRaw(MyProtocol::encodeMessage(
                    MyType::HEARTBEAT_RESP, request.id_, request.payload_));
                return;
            }

            // 幂等查询：客户端断开重连后按 request_id 查结果。
            // 同步 DB 读，但发生在业务线程（不在 IO 线程），也不占引擎队列。
            if (request.type_ == MyType::TASK_QUERY_REQ)
            {
                if (!task_store)
                {
                    conn->sendRaw(MyProtocol::encodeMessage(
                        MyType::TASK_QUERY_RESP, request.id_, "DB_DISABLED"));
                    return;
                }

                // payload 形如 "<request_id>[ <token>]"
                const auto space_pos = request.payload_.find(' ');
                const std::string id_part = request.payload_.substr(0, space_pos);
                const std::string token_part = (space_pos == std::string::npos)
                    ? std::string() : request.payload_.substr(space_pos + 1);

                uint32_t qid = 0;
                try { qid = static_cast<uint32_t>(std::stoul(id_part)); }
                catch (...) { qid = 0; }

                std::string body = "NOT_FOUND";
                if (!config.query_secret.empty() &&
                    !crypto::VerifyQueryToken(qid, token_part, config.query_secret))
                {
                    // 配置了密钥就必须带对令牌，否则不泄漏"这个 id 存不存在"
                    body = "FORBIDDEN";
                }
                else
                {
                    store::TaskRecord rec;
                    if (qid != 0 && task_store->Query(qid, rec))
                    {
                        body = "OK " + std::to_string(static_cast<int>(rec.status)) + " " + rec.result;
                    }
                }

                conn->sendRaw(MyProtocol::encodeMessage(
                    MyType::TASK_QUERY_RESP, request.id_, body));
                return;
            }

            // 第一阶段只处理明确约定的Runtime业务请求
            if (request.type_ != MyType::RUNTIME_TASK_REQ)
            {
                conn->sendRaw(MyProtocol::encodeMessage(
                    MyType::ERROR_RESP, request.id_, "UNSUPPORTED_MESSAGE_TYPE"));
                return;
            }

            
            // 将任务提交给长期运行的 RuntimeEngine，异步执行。
            // 保存连接和客户端请求 ID，以便任务完成后返回原请求的响应。
            const auto requestId = request.id_;   // 帧头 id（网关的 new_id），只用于回包路由
            std::string input = request.payload_;
            uint32_t db_id = requestId;            // 直连后端时没有前缀，用帧头 id

            // 网关会在 payload 前加 "o:<original_id>|"：幂等键与查询令牌都绑客户端 id，
            // 这样跨重连 / 跨网关重启都能验签与查库。
            if (input.rfind("o:", 0) == 0)
            {
                const auto bar = input.find('|');
                if (bar != std::string::npos)
                {
                    try
                    {
                        db_id = static_cast<uint32_t>(std::stoul(input.substr(2, bar - 2)));
                    }
                    catch (...)
                    {
                        db_id = requestId;
                    }
                    input = input.substr(bar + 1);
                }
            }

            // 用逻辑 clientId（不是 fd）：fd 会被内核复用，不能当身份。
            const auto clientId = conn->clientId();

            // 幂等受理（状态机版）：
            //   第一次 / 失败未超上限 → 执行
            //   正在执行            → TASK_PROCESSING（不重复执行）
            //   已有终态            → 直接返回结果
            //   超过重试上限        → RETRY_EXCEEDED
            if (config.db_dedup && task_store)
            {
                const auto claim = task_store->TryClaim(db_id, clientId, clientId);
                switch (claim.outcome)
                {
                case store::ClaimOutcome::New:
                case store::ClaimOutcome::Retry:
                    break;   // 继续执行

                case store::ClaimOutcome::Processing:
                    conn->sendRaw(MyProtocol::encodeMessage(
                        MyType::RUNTIME_TASK_FAILED, requestId, "TASK_PROCESSING"));
                    return;

                case store::ClaimOutcome::Done:
                    if (claim.record.status == store::TaskStatus::Succeeded)
                    {
                        conn->sendRaw(MyProtocol::encodeMessage(
                            MyType::RUNTIME_TASK_RESP, requestId, claim.record.result));
                    }
                    else
                    {
                        conn->sendRaw(MyProtocol::encodeMessage(
                            MyType::RUNTIME_TASK_FAILED, requestId,
                            claim.record.error.empty() ? "TASK_ALREADY_FINISHED" : claim.record.error));
                    }
                    return;

                case store::ClaimOutcome::Rejected:
                    conn->sendRaw(MyProtocol::encodeMessage(
                        MyType::RUNTIME_TASK_FAILED, requestId, "RETRY_EXCEEDED"));
                    return;

                case store::ClaimOutcome::Error:
                    // DB 故障：降级为"不启用 dedup"，继续执行，不丢请求
                    break;
                }
            }

            // 查询令牌：在业务线程（work 池）算，不占 IO 线程。
            // 客户端拿它来证明"这个 request_id 是我的"——没有它，知道 id 就能查别人结果。
            // 用 HMAC 而不是随机数：服务端不用存 token 表，验签时重算一次即可（无状态）。
            const std::string query_token = config.query_secret.empty()
                ? std::string()
                : crypto::MakeQueryToken(db_id, config.query_secret);

            // ★ 这里刻意【不做】限流。
            // 后端看到的连接是网关的复用连接（一条连接承载所有客户端流量），
            // 按连接限流会把整片流量误判成"单客户端超速"——压测实测：50 客户端
            // 10 秒只有 630 个成功（= 3 条后端连接 × 210）。
            // 客户端准入限流只在网关做（见 gateway_main.cpp），维度才对。
            const bool accepted = runtimeEngine.submit(clientId, input, [conn, requestId, db_id, clientId, task_store, query_token]
                (const std::shared_ptr<runtime::RuntimeTask>& task, runtime::WorkerExecutionResult result)
            {
                // 关闭期间连接可能已经进了 Closing, sendResponse 会静默丢掉
                // 这是预期的, 不是 bug。见 docs/shutdown-semantics.md
                // 别在这里加"关闭时也回最后一帧"的逻辑, 会把停服时序搞乱
                if (task && result == runtime::WorkerExecutionResult::SUCCEEDED)
                {
                    // 这个 lambda 运行在 RuntimeEngine 的 worker 线程里：
                    // encode 在这里做，IO 线程只收字节
                    std::string resp = task->result();
                    if (!query_token.empty()) resp += "|token=" + query_token;

                    conn->sendRaw(MyProtocol::encodeMessage(
                        MyType::RUNTIME_TASK_RESP, requestId, resp));

                    // 终态落库：这里只入队，真正的写由 TaskStore 的写线程做。
                    // 引擎线程不能被一次 DB 写拖住。
                    if (task_store)
                    {
                        task_store->SubmitTerminal(db_id, clientId, clientId,
                            store::TaskStatus::Succeeded, task->result(), "");
                    }
                }
                else
                {
                    const std::string error = task && !task->error().empty() ? task->error() : "TASK_EXECUTION_FAILED";

                    std::string resp = error;
                    if (!query_token.empty()) resp += "|token=" + query_token;

                    conn->sendRaw(MyProtocol::encodeMessage(
                        MyType::RUNTIME_TASK_FAILED, requestId, resp));

                    if (task_store)
                    {
                        const auto st = (error == "CLIENT_DISCONNECTED")
                            ? store::TaskStatus::Cancelled
                            : store::TaskStatus::Failed;
                        task_store->SubmitTerminal(db_id, clientId, clientId, st, "", error);
                    }
                }
            });

            if (accepted && task_store && config.db_dedup)
            {
                // 状态机：Pending -> Running；失败说明已被别的请求领走
                task_store->MarkRunning(db_id);
            }

            // 受理回执：任务还没跑就先回一帧，把查询令牌交给客户端。
            // 否则客户端在任务完成前断线，就永远拿不到令牌、之后也查不到结果。
            if (accepted && !query_token.empty())
            {
                conn->sendRaw(MyProtocol::encodeMessage(
                    MyType::TASK_ACCEPTED, requestId, "ACCEPTED|token=" + query_token));
            }

            if (!accepted)
            {
                conn->sendRaw(MyProtocol::encodeMessage(
                    MyType::RUNTIME_TASK_FAILED, requestId, "TASK_SUBMISSION_FAILED"));

                if (task_store)
                {
                    task_store->SubmitTerminal(db_id, clientId, clientId,
                        store::TaskStatus::Failed, "", "TASK_SUBMISSION_FAILED");
                }
            }
        }
        catch (const std::bad_any_cast&)
        {
            LOG_ERROR("[Backend] invalid message type");
        }
        catch (const std::exception& e)
        {
            LOG_ERROR("[Backend] runtime request failed: " + std::string(e.what()));
        }
        catch (...)
        {
            LOG_ERROR("[Backend] unknown runtime request failure");
        }
        
    });

    bool started = false;
    {
        BackendRegistration registration(config.port);
        registration.start();
        deregister_hook = [&registration]() { registration.Deregister(); };
        // 使用 Server 内置 SignalHandler；仅主线程在 start 返回后停止 Server。
        started = server.start();
        deregister_hook = nullptr;   // registration 即将析构，防悬垂
    } // 停止并 join 续租线程，然后尽力注销；Server 和 RedisPool 仍然有效。
    server.stop();

    // 退出时打印一行指标快照：压测脚本用它断言"连接构造数 == 析构数"（无泄漏）。
    // 现在没有 /metrics 端点，日志是唯一的外部可观测出口。
    // 同时写 stderr：异步日志是缓冲落盘的，压测脚本按 stdout/stderr 抓更可靠。
    LOG_INFO("[Backend] metrics: " + Metrics::Summary());
    std::cerr << "[Backend] metrics: " << Metrics::Summary() << '\n';

    if (!started) std::cerr << "[Backend] server start failed\n";
    return started ? 0 : 1;
}
catch (const std::exception& e)
{
    std::cerr << "[Backend] startup/runtime failure: " << e.what() << '\n';
    return 1;
}