#include "Common/Config.h"
#include "Common/TraceId.h"
#include "Logger/AsyncLogger.h"
#include "DB/RedisPool.h"
#include "Gateway/ServiceRegistry.h"
#include "Server/Server.h"
#include "Reactor/Channel.h"
#include "Reactor/EventLoop.h"
#include "Net/Socket.h"
#include "ThreadPool/Task.h"
#include "Gateway/GatewayState.h"

#include <iostream>
#include <sstream>
#include <memory>
#include <any>
#include <vector>
#include <thread>
#include <chrono>
#include <atomic>
#include <unordered_map>
#include <mutex>
#include <unordered_set>




// 接管所有现存后台线程，并为每条线程提供可中断的停止通路。
class BackgroundThread {
public:
    template<class F>
    BackgroundThread(std::atomic<bool>& stop, std::mutex& mutex, std::condition_variable& cv, F&& fn)
        : stop_(stop), mutex_(mutex), cv_(cv), thread_(std::forward<F>(fn)) {}
    ~BackgroundThread() 
    {
        { std::lock_guard<std::mutex> lock(mutex_); stop_ = true; }
        cv_.notify_all();
        join();
    }
    bool joinable() const { return thread_.joinable(); }
    void join() { if (thread_.joinable()) thread_.join(); }
private:
    std::atomic<bool>& stop_;
    std::mutex& mutex_;
    std::condition_variable& cv_;
    std::thread thread_;
};

int main(int argc, char* argv[]) try
{
    try
    {
        Config::instance().parseArgs(argc, argv);
    } 
    catch (const std::exception& e) 
    {
        std::cerr << "Configuration error: " << e.what() << '\n';
        return 1;
    }

    // 1.启动服务发现
    const auto& cfg = Config::instance();
    auto redis_pool = std::make_shared<RedisPool>(cfg.redis_host, cfg.redis_port, 4);
    ServiceRegistry registry(redis_pool, "backend_service");

    // 服务发现兜底：Redis 不可用时用 --static-backends 的静态列表启动
    if (!Config::instance().static_backends.empty())
    {
        std::vector<ServiceInstance> seeds;
        std::stringstream ss(Config::instance().static_backends);
        std::string item;
        while (std::getline(ss, item, ','))
        {
            const auto pos = item.find(':');
            if (pos == std::string::npos) continue;
            ServiceInstance inst;
            inst.service_name = "backend_service";
            inst.instance_id = "static-" + item;
            inst.host = item.substr(0, pos);
            inst.port = static_cast<uint16_t>(std::atoi(item.substr(pos + 1).c_str()));
            if (inst.port != 0) seeds.push_back(std::move(inst));
        }
        registry.SeedStatic(seeds);
    }
    registry.Start(2);

    LOG_INFO("[Gateway] service discovery started, watching backend_service");

    // 2.创建共享状态
    auto state = std::make_shared<GatewayState>();

    // 2.1 可选的全局令牌桶：每连接桶挡不住"多开连接"（1000 连接 × 100/s），
    //     全局限总量。0 = 关闭（默认），保持行为不变。
    if (Config::instance().global_rate_limit_per_sec > 0)
    {
        const double rate = static_cast<double>(Config::instance().global_rate_limit_per_sec);
        const double burst = (Config::instance().global_rate_burst > 0)
            ? static_cast<double>(Config::instance().global_rate_burst)
            : rate;
        state->global_bucket = std::make_unique<TokenBucket>(burst, rate);
        LOG_INFO("[Gateway] global rate limit enabled: burst=" + std::to_string(static_cast<long long>(burst))
                 + " rate/s=" + std::to_string(static_cast<long long>(rate)));
    }

    // 3.启动服务器，接收客户端连接
    Server server;

    // 3.1连接工厂：用 MyProtocol
    server.setcreator([](int afd, EventLoop* loop) -> std::shared_ptr<Connection>
    {
        auto channel  = std::make_unique<Channel>(afd);
        auto protocol = std::make_unique<MyProtocol>();
        // 网关按真实客户端连接限流：容量/速率来自 --rate-burst / --rate-limit
        const auto& cfg = Config::instance();
        const double capacity = (cfg.rate_limit_per_sec == 0)
            ? 0.0
            : static_cast<double>(cfg.rate_limit_burst);
        return std::make_shared<Connection>(
            afd, std::move(channel), loop, std::move(protocol),
            capacity, static_cast<double>(cfg.rate_limit_per_sec));
    });

    // 3.2业务处理器: 按值捕获state
    // 定义lambda
    auto business_handler = [state](std::shared_ptr<Connection> conn, const std::any& message)
    {
        try
        {
            auto msg = std::any_cast<MyMessage>(message);
            int fd = conn->getChannel()->getFd();

            // 判断消息来源 是后端为真
            bool is_backend = false;
            {
                std::lock_guard<std::mutex> lock(state->backend_fds_mutex);
                auto it = state->backend_fds.find(fd);
                is_backend = it != state->backend_fds.end() && it->second.lock() == conn;
            }

            // 是后端相应
            if (is_backend)
            {
                // 只有"我们自己发的探活"的响应才用来更新健康状态。
                // 判据是 id（登记在 outstanding_probes 里），不是类型：
                // 客户端自己的心跳响应也是 HEARTBEAT_RESP，按类型判会把它们吞掉。
                if (msg.type_ == MyType::HEARTBEAT_RESP && state->ConsumeProbeId(msg.id_))
                {
                    // 更新对应后端的last_pong_ms
                    long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>
                    (std::chrono::steady_clock::now().time_since_epoch()).count();

                    std::lock_guard<std::mutex> lock(state->backends_mutex);
                    for (auto& e : state->backends)
                    {
                        if (e.conn->getChannel()->getFd() == fd)
                        {
                            e.last_pong_ms = now_ms; // stroe 原子写入
                            e.healthy = true; // 恢复健康
                            break;
                        }
                    }
                    return;
                }

                // 后端响应 -> 查表找原客户端
                PendingRequest req;
                bool found = false;
                bool release_inflight = false;
                uint32_t new_id = msg.id_;

                {
                    std::lock_guard<std::mutex> lock(state->pending_mutex);
                    auto it = state->pending.find(new_id);
                    if (it != state->pending.end() && it->second.backend_conn.lock() == conn)
                    {
                        req = it->second;
                        // 受理回执（TASK_ACCEPTED）不是终态：保留 pending，
                        // 否则后续的终态响应会变成 "unknown id" 被丢掉。
                        if (msg.type_ != MyType::TASK_ACCEPTED)
                        {
                            state->pending.erase(it);
                            release_inflight = true;   // 终态才归还"在途"
                        }
                        found = true;
                    }
                }

                // 锁外归还，避免和 backends_mutex 形成嵌套
                if (release_inflight) state->release_backend(conn);

                if (!found)
                {
                    state->metrics.unknown_responses.fetch_add(1);
                    LOG_WARN("[Gateway] backend response for unknown id=" + std::to_string(new_id));
                    return;
                }

                auto client = req.client_conn.lock(); // 判断conn是不是还活着吧weak->shared
                if (!client)
                {
                    state->metrics.dropped_client_gone.fetch_add(1);
                    LOG_WARN("[Gateway] client gone, drop response new_id=" + std::to_string(new_id));
                    return;
                }

                // 还原原始requestId
                msg.id_ = req.original_id;
                client->sendResponse(msg);

                state->metrics.backend_responses.fetch_add(1);
                LOG_INFO("[Gateway] returned: new_id=" + std::to_string(new_id) + " -> orig_id=" + std::to_string(req.original_id));
                return;
            }

            // 是客户端,处理
            // 0.准入限流：两级
            //   a) 全局桶（可选）：封住"多开连接"绕过——1000 条连接 × 100/s 就是 10 万/s。
            //      代价是不公平：一个客户端能吃光全局额度。真公平要按身份限流，协议暂无身份。
            //   b) 每连接桶：防单点超速。
            // 先查全局（更便宜、更硬的上限），再查每连接。
            {
                const double now_sec = std::chrono::duration<double>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (!state->allowGlobal(now_sec))
                {
                    state->metrics.global_rate_limited.fetch_add(1);
                    conn->sendResponse(MyMessage{MyType::ERROR_RESP, msg.id_, "RATE_LIMITED"});
                    return;
                }
            }

            if (!conn->allowRequest())
            {
                state->metrics.rate_limited.fetch_add(1);
                conn->sendResponse(MyMessage{MyType::ERROR_RESP, msg.id_, "RATE_LIMITED"});
                return;
            }

            // 1.选一个后端轮询
            // 优先按客户端粘性选；目标后端不可用时回退到 least-inflight
            auto backend = state->pick_backend_for_client(conn->clientId());
            if (!backend) backend = state->pick_backend();
            if (!backend)
            {
                state->metrics.no_backend.fetch_add(1);
                LOG_ERROR("[Gateway] no backend available");
                conn->sendResponse(MyMessage{MyType::ERROR_RESP, msg.id_, "NO_BACKEND"});
                return;
            }

            const uint32_t original_id = msg.id_;
            if (!backend->isConnected())
            {
                conn->sendResponse(MyMessage{MyType::ERROR_RESP, original_id, "BACKEND_DISCONNECTED"});
                return;
            }

            // 稳定 new_id：TTL 内同一 (clientId, original_id) 复用同一个 id，
            // 这样客户端重试传到后端的幂等键不变，后端的唯一键/状态机才能识别"同一个请求"。
            const uint32_t new_id = state->ReuseOrAllocNewId(conn->clientId(), original_id);
            if (new_id == 0)
            {
                conn->sendResponse(MyMessage{MyType::ERROR_RESP, original_id, "REQUEST_ID_EXHAUSTED"});
                return;
            }
            {
                std::lock_guard<std::mutex> lock(state->pending_mutex);
                // 覆盖旧条目：同一 new_id 的重复请求，用最新连接接收响应
                state->pending[new_id] = PendingRequest{conn, backend, original_id, std::chrono::steady_clock::now()};
            }

            // 4.重写requestId
            // 把客户端原始 id 透传给后端：幂等键和查询令牌都绑它（跨重连稳定），
            // 帧头 id 仍用 new_id 做回包路由。
            if (msg.type_ == MyType::RUNTIME_TASK_REQ)
            {
                msg.payload_ = "o:" + std::to_string(original_id) + "|" + msg.payload_;
            }
            msg.id_ = new_id;

            // 5.转发到后端
            state->metrics.total_requests.fetch_add(1);
            state->metrics.forwarded.fetch_add(1);

            LOG_INFO("[Gateway] forward: orig_id=" + std::to_string(original_id) + " -> new_id=" + std::to_string(new_id)
                        + " type=" + std::to_string(static_cast<int>(msg.type_)));

            // 打 trace：网关是入口，trace_id 在这里生成，随 payload 透传到后端
            const uint64_t trace_id = trace::MakeTraceId();
            msg.payload_ = trace::Prefix(trace_id) + msg.payload_;
            backend->sendResponse(msg);

        }
        catch (const std::bad_any_cast& e)
        {
            LOG_ERROR("[Gateway] bad_any_cast: " + std::string(e.what()));
        }
    };

    // Server 用lambda定义（客户端连接）
    server.setBusinessHandler(business_handler);

    // 3.3关闭回调
    server.setCloseCallback([state](int fd)
    {
        std::lock_guard<std::mutex> lock(state->pending_mutex);
        for (auto it = state->pending.begin(); it != state->pending.end();) {
            auto client = it->second.client_conn.lock();
            if (!client || client->getChannel()->getFd() == fd) it = state->pending.erase(it);
            else ++it;
        }
        LOG_INFO("[Gateway] client closed: fd=" + std::to_string(fd));
    });

    LOG_INFO("[Gateway] listening on port " + std::to_string(Config::instance().port));

    // 4.连接所有后端
    // 拿主eventloop
    EventLoop* loop = server.getMainLoop();

    // 拿当前所有后端
    auto backends = registry.GetSnapshot();
    LOG_INFO("[Gateway] connecting to " + std::to_string(backends.size()) + " backends");

    // 连接所有后端
    for (const auto& inst : backends)
    {
        // 1.建立非阻塞fd tcp链接
        Socket sock;
        if (!sock.m_connect(inst.host, inst.port))
        {
            LOG_ERROR("[Gateway] connect to " + inst.address() + " failed");
            continue;
        }

        int fd = sock.release(); //交出fd所有权

        // 2.创建Connection
        auto channel  = std::make_unique<Channel>(fd);
        auto protocol = std::make_unique<MyProtocol>();
        auto conn = std::make_shared<Connection>(fd, std::move(channel), loop, std::move(protocol));

        // 3.绑定读写回调
        conn->init();
        conn->setBusinessHandler(business_handler); // 把之前应以的lambda传入 之前io提交做了
        // 关键：出站连接的 Task 也要能提交（否则后端响应没人处理）
        conn->setCallBack([&server](Task&& task) 
        {
            return server.submitWork(std::move(task));
        });

        // 4.设置关闭回调
        conn->setcloseCallback([loop, state, weak_conn = std::weak_ptr<Connection>(conn)](int fd) 
        {
            LOG_INFO("[Gateway] backend closed: fd=" + std::to_string(fd));
            state->fail_backend(weak_conn.lock());
            {
                std::lock_guard<std::mutex> lock(state->backend_fds_mutex);
                state->backend_fds.erase(fd);
            }

            // 从后端列表移除，避免 pick_backend 选到已关闭的连接
            {
                std::lock_guard<std::mutex> lock(state->backends_mutex);
                for (auto it = state->backends.begin(); it != state->backends.end(); ++it)
                {
                    if (it->conn && it->conn->getChannel()->getFd() == fd)
                    {
                        state->backends.erase(it);
                        break;
                    }
                }
            }
            // 在 accept 线程复用该文件描述符（fd）之前，身份标识已被清除
            loop->removeConnection(fd);
        });

        // 5.注册到epoll
        loop->updateChannel(conn->getChannel(), EPOLLIN);

        {
            std::lock_guard<std::mutex> lock(state->backends_mutex);
            state->backends.push_back({inst.address(), conn});   // ← 存地址 + conn
        }

        {
            std::lock_guard<std::mutex> lock(state->backend_fds_mutex);
            state->backend_fds.emplace(fd, conn);
        }

        conn->setIdleTimeoutEnabled(false);
        loop->updateConnection(conn);
        LOG_INFO("[Gateway] connected to " + inst.address());
    }

    // 5.心跳线程：每 5 秒给每个后端发心跳 (同时用于健康检测)
    std::atomic<bool> heartbeat_stop{false};
    std::mutex hb_mutex;
    std::condition_variable hb_cv;

    BackgroundThread hb_thread(heartbeat_stop, hb_mutex, hb_cv, [state, &heartbeat_stop, &hb_mutex, &hb_cv]()
    {
        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(hb_mutex);
                hb_cv.wait_for(lock, std::chrono::seconds(5), [&] { return heartbeat_stop.load(); });

                if (heartbeat_stop) break;
            }

            // 持锁拷贝一份，锁外遍历
            std::vector<std::shared_ptr<Connection>> snapshot;
            {
                std::lock_guard<std::mutex> lock(state->backends_mutex);
                for (auto& e : state->backends) snapshot.push_back(e.conn);
            }

            for (auto& conn : snapshot)
            {
                MyMessage hb;
                hb.type_    = MyType::HEARTBEAT_REQ;
                hb.id_      = state->AllocProbeId();   // 保留 id 段，便于区分客户端心跳
                hb.payload_ = "";
                conn->sendResponse(hb);
            }
            LOG_INFO("[Gateway] heartbeat sent to " + std::to_string(snapshot.size()) + " backends");
        }
    });

    // 6.健康检测线程: 每3秒扫一次,检测假死后端
    std::atomic<bool> health_stop {false};
    std::mutex health_mutex;
    std::condition_variable health_cv;

    BackgroundThread health_thread(health_stop, health_mutex, health_cv, [state, &health_stop, &health_mutex, &health_cv]()
    {
        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(health_mutex);
                health_cv.wait_for(lock, std::chrono::seconds(5), [&] { return health_stop.load(); });

                if (health_stop) break;
            }

            long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>
            (std::chrono::steady_clock::now().time_since_epoch()).count();

            std::lock_guard<std::mutex> lock(state->backends_mutex);
            for (auto& e : state->backends)
            {
                long long last = e.last_pong_ms;
                if (last == 0) continue; // 刚启动还没pong, 跳过

                long long elapsed = now_ms - last;
                if (elapsed > 15000) // 15秒没pong
                {
                    if (e.healthy)
                    {
                        LOG_WARN("[Gateway] backend unhealthy: " + e.addr + " (no pong for " + std::to_string(elapsed / 1000) + "s)");
                    }
                    e.healthy = false;
                }
                else
                {
                    if (!e.healthy)
                    {
                        LOG_INFO("[Gateway] backend recovered: " + e.addr);
                        e.healthy = true;
                    }
                }
            }
        }
    });

    // 7.Metrics打印线程: 每30秒打印一次
    std::atomic<bool> metrics_stop{false};
    std::mutex metrics_mutex;
    std::condition_variable metrics_cv;

    BackgroundThread metrics_thread(metrics_stop, metrics_mutex, metrics_cv, [state, &metrics_stop, &metrics_mutex, &metrics_cv]()
    {
        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(metrics_mutex);
                metrics_cv.wait_for(lock, std::chrono::seconds(5), [&] { return metrics_stop.load(); });

                if (metrics_stop) break;
            }

            auto& m = state->metrics;

            LOG_INFO("     Gateway Metrics     ");
            LOG_INFO("total_requests:      " + std::to_string(m.total_requests.load()));
            LOG_INFO("forwarded:           " + std::to_string(m.forwarded.load()));
            LOG_INFO("no_backend:          " + std::to_string(m.no_backend.load()));
            LOG_INFO("backend_responses:   " + std::to_string(m.backend_responses.load()));
            LOG_INFO("pending_timeouts:    " + std::to_string(m.pending_timeouts.load()));
            LOG_INFO("unknown_responses:   " + std::to_string(m.unknown_responses.load()));
            LOG_INFO("dropped_client_gone: " + std::to_string(m.dropped_client_gone.load()));

            size_t pending_size = 0;
            {
                std::lock_guard<std::mutex> lock(state->pending_mutex);
                pending_size = state->pending.size();
            }
            LOG_INFO("pending_size:        " + std::to_string(pending_size));

            LOG_INFO("backends: ");
            std::lock_guard<std::mutex> lock (state->backends_mutex);
            for (auto& e : state->backends)
            {
                LOG_INFO("  " + e.addr + "  healthy=" + (e.healthy ? "yes" : "no") + "  requests=" + std::to_string(e.request_count));
            }
        }
    });

    // 8.动态节点更新: 监控serviceRegistry变化
    std::atomic<bool> monitor_stop {false};
    std::mutex monitor_mutex;
    std::condition_variable monitor_cv;

    BackgroundThread monitor_thread(monitor_stop, monitor_mutex, monitor_cv, [state, loop, &registry
        , business_handler, &server, &monitor_stop, &monitor_mutex,  &monitor_cv]()
    {
        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(monitor_mutex);
                monitor_cv.wait_for(lock, std::chrono::seconds(5), [&] { return monitor_stop.load(); });

                if (monitor_stop) break;
            }

            auto instances = registry.GetSnapshot();

            // 期望的地址集合
            std::unordered_set<std::string> expected;
            for (auto& inst : instances) expected.insert(inst.address());

            // 移除消失的节点 (持锁找出, 锁外处理)
            std::vector<std::pair<std::string, std::shared_ptr<Connection>>> to_remove;
            {
                std::lock_guard<std::mutex> lock(state->backends_mutex);
                for (auto it = state->backends.begin(); it != state->backends.end(); )
                {
                    if (expected.count(it->addr) == 0)
                    {
                        to_remove.push_back({it->addr, it->conn});
                        it = state->backends.erase(it);
                    }
                    else ++it;
                }
            }
            for (auto& [addr, conn] : to_remove)
            {
                // Keep backend identity until its loop-thread close callback finishes.
                conn->close();
                LOG_INFO("[Gateway] removed backend: " + addr);
            }

            // 添加新节点
            for (auto& inst : instances)
            {
                if (state->has_addr(inst.address())) continue;

                // 在监控线程建立 TCP 链接 (阻塞connect 不卡loop)
                Socket sock;
                if (!sock.m_connect(inst.host, inst.port))
                {
                    LOG_ERROR("[Gateway] dynamic connect to " + inst.address() + " failed");
                    continue;
                }
                int fd = sock.release();

                // Retain fd ownership even if the loop rejects or never executes this callback.
                auto fdOwner = std::shared_ptr<int>(new int(fd), [](int* p) { if (*p >= 0) ::close(*p); delete p; });
                loop->runInLoop([state, loop, fd, fdOwner, addr = inst.address(), business_handler, &server]()
                {
                    if (!loop->acceptsConnections() || state->has_addr(addr)) return;
                    auto channel = std::make_unique<Channel> (fd);
                    auto protocol = std::make_unique<MyProtocol>();
                    auto conn = std::make_shared<Connection>(fd, std::move(channel), loop, std::move(protocol));

                    *fdOwner = -1;
                    conn->init();
                    conn->setIdleTimeoutEnabled(false);
                    loop->updateConnection(conn);
                    conn->setBusinessHandler(business_handler);
                    conn->setCallBack([&server](Task&& task) 
                    {
                        return server.submitWork(std::move(task));
                    });

                    loop->updateChannel(conn->getChannel(), EPOLLIN);

                    conn->setcloseCallback([loop, state, weak_conn = std::weak_ptr<Connection>(conn)](int fd)
                    {
                        LOG_INFO("[Gateway] backend closed: fd=" + std::to_string(fd));
                        state->fail_backend(weak_conn.lock());

                        // 从后端列表移除，避免 pick_backend 选到已关闭的连接
                        {
                            std::lock_guard<std::mutex> lock(state->backends_mutex);
                            for (auto it = state->backends.begin(); it != state->backends.end(); ++it)
                            {
                                if (it->conn && it->conn->getChannel()->getFd() == fd)
                                {
                                    state->backends.erase(it);
                                    break;
                                }
                            }
                        }
                        {
                            std::lock_guard<std::mutex> lock(state->backend_fds_mutex);
                            state->backend_fds.erase(fd);
                        }
                        loop->removeConnection(fd);
                    });

                    {
                        std::lock_guard<std::mutex> lock(state->backends_mutex);
                        state->backends.push_back({addr, conn});
                    }
                    {
                        std::lock_guard<std::mutex> lock(state->backend_fds_mutex);
                        state->backend_fds.emplace(fd, conn);
                    }

                    LOG_INFO("[Gateway] dynamically added backend: " + addr);
                });
            }
        }
    });

    // 9.超时清理线程：每 10 秒扫一次 pending，清掉超过 30 秒的
    std::atomic<bool> cleanup_stop{false};
    std::mutex cleanup_mutex;
    std::condition_variable cleanup_cv;

    BackgroundThread cleanup_thread(cleanup_stop, cleanup_mutex, cleanup_cv, [state, &cleanup_stop, &cleanup_mutex, &cleanup_cv]()
    {
        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(cleanup_mutex);
                cleanup_cv.wait_for(lock, std::chrono::seconds(5), [&] { return cleanup_stop.load(); });

                if (cleanup_stop) break;
            }

            auto now = std::chrono::steady_clock::now();

            // 先收集要清理的条目（持锁），再锁外发响应
            std::vector<std::pair<std::shared_ptr<Connection>, uint32_t>> timeouts;

            {
                std::lock_guard<std::mutex> lock(state->pending_mutex);
                for (auto it = state->pending.begin(); it != state->pending.end(); )
                {
                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - it->second.created_at).count();

                    if (elapsed > 30)
                    {
                        auto client = it->second.client_conn.lock();
                        if (client)
                        {
                            timeouts.push_back({client, it->second.original_id});
                        }
                        it = state->pending.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }

            // 顺带清理过期的 new_id 映射（TTL 60s）
            state->CleanupRecentIds(now, std::chrono::seconds(60));

            // 锁外发超时响应
            for (auto& [client, orig_id] : timeouts)
            {
                state->metrics.pending_timeouts.fetch_add(1);

                MyMessage err;
                err.type_    = MyType::ERROR_RESP;
                err.id_      = orig_id;
                err.payload_ = "TIMEOUT";
                client->sendResponse(err);

                LOG_WARN("[Gateway] pending timeout: orig_id=" + std::to_string(orig_id));
            }
        }
    });

    // 10.启动主循环（阻塞）
    bool started = false;
    try { started = server.start(); }
    catch (const std::exception& e) { std::cerr << "Server failure: " << e.what() << '\n'; }
    if (!started) LOG_ERROR("[Gateway] server start failed");

    // 11. 清理：通知所有线程退出
    {
        std::lock_guard<std::mutex> lock(health_mutex);
        health_stop = true;
    }
    health_cv.notify_all();
    if (health_thread.joinable()) health_thread.join();

    {
        std::lock_guard<std::mutex> lock(metrics_mutex);
        metrics_stop = true;
    }
    metrics_cv.notify_all();
    if (metrics_thread.joinable()) metrics_thread.join();

    {
        std::lock_guard<std::mutex> lock(monitor_mutex);
        monitor_stop = true;
    }
    monitor_cv.notify_all();
    if (monitor_thread.joinable()) monitor_thread.join();

    {
        std::lock_guard<std::mutex> lock(cleanup_mutex);
        cleanup_stop = true;
    }
    cleanup_cv.notify_all();
    if (cleanup_thread.joinable()) cleanup_thread.join();

    {
        std::lock_guard<std::mutex> lock(hb_mutex);
        heartbeat_stop = true;
    }
    hb_cv.notify_all();
    if (hb_thread.joinable()) hb_thread.join();

    // 在关闭主循环出站连接之前，先等待生产者线程结束。
    loop->closeAllConnections();
    server.stop();
    { std::lock_guard<std::mutex> lock(state->pending_mutex); state->pending.clear(); }
    registry.Stop();
    return started ? 0 : 1;
}
catch (const std::exception& e) {
    std::cerr << "Gateway startup/runtime failure: " << e.what() << '\n';
    return 1;
}