#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <unordered_set>

#include "Common/ConsistentHash.h"
#include "Common/TokenBucket.h"
#include "Gateway/PendingRequest.h"
#include "Protocol/MyProtocol.h"



//网关状态,把要转发的打包到一起,方便,不会漏
struct GatewayState
{
    // 后端: 地址 + Connection 支持后来后端获得
    struct BackendEntry
    {
        std::string addr;
        std::shared_ptr<Connection> conn;

        // 健康状态
        long long last_pong_ms{std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()}; // 最后收到heartbeat_resp的时间
        bool healthy{true};
        uint64_t request_count{0}; // 这个后端处理了多少请求（累计）
        int inflight{0};           // 当前在途请求数（回包后 -1），用于负载感知路由
    };

    // 用于轮询
    std::vector<BackendEntry> backends;
    std::mutex backends_mutex;

    // 请求映射:newid->(客户端连接 + id)
    std::unordered_map<uint32_t, PendingRequest> pending;
    std::mutex pending_mutex;

    // 全局requestId 生成器
    std::atomic<uint64_t> next_new_id{1};

    // ── 稳定 new_id 映射 ──
    // 幂等的唯一性靠"客户端重试时幂等键不变"。但网关会把 requestId 重写成
    // 全局 new_id；如果每次转发都换新 id，后端就无法识别"同一个请求"。
    // 所以这里按 (clientId, original_id) 记住最近用过的 new_id，TTL 内复用。
    //
    // 边界：clientId 是连接级身份，跨重连会变。跨重连的幂等需要协议里有
    // 稳定的客户端标识（如客户端生成的 UUID 或查询令牌），当前协议没有。
    struct RecentIdEntry
    {
        uint32_t new_id{0};
        std::chrono::steady_clock::time_point ts;
    };
    std::unordered_map<uint64_t, RecentIdEntry> recent_ids;
    std::mutex recent_mutex;

    uint32_t ReuseOrAllocNewId(uint64_t client_id, uint32_t original_id)
    {
        const uint64_t key = (client_id << 32) | static_cast<uint64_t>(original_id);
        {
            std::lock_guard<std::mutex> lock(recent_mutex);
            auto it = recent_ids.find(key);
            if (it != recent_ids.end()) return it->second.new_id;
        }

        const uint64_t id = next_new_id.fetch_add(1);
        if (id > UINT32_MAX) return 0;

        {
            std::lock_guard<std::mutex> lock(recent_mutex);
            recent_ids[key] = RecentIdEntry{static_cast<uint32_t>(id),
                                            std::chrono::steady_clock::now()};
        }
        return static_cast<uint32_t>(id);
    }

    void CleanupRecentIds(std::chrono::steady_clock::time_point now, std::chrono::seconds ttl)
    {
        std::lock_guard<std::mutex> lock(recent_mutex);
        for (auto it = recent_ids.begin(); it != recent_ids.end(); )
        {
            if (now - it->second.ts > ttl) it = recent_ids.erase(it);
            else ++it;
        }
    }

    // ── 探活 id ──
    // 问题：以前用"类型 == HEARTBEAT_RESP"来识别"网关自己的探活回包"，
    // 但客户端自己的心跳响应也是这个类型，于是被网关吞掉，客户端永远收不到。
    // 修法：探活请求使用保留 id 段 + 登记到 outstanding_probes，
    // 收到响应时先按 id 查表——类型只表示语义，不能表示来源。
    static constexpr uint32_t PROBE_ID_BASE = 0xF0000000u;
    std::atomic<uint32_t> next_probe_seq{1};
    std::unordered_set<uint32_t> outstanding_probes;
    mutable std::mutex probes_mutex;

    uint32_t AllocProbeId()
    {
        const uint32_t id = PROBE_ID_BASE | (next_probe_seq.fetch_add(1) & 0x0FFFFFFFu);
        std::lock_guard<std::mutex> lock(probes_mutex);
        outstanding_probes.insert(id);
        return id;
    }

    // 命中说明"这是我们自己发的探活响应"；未命中说明是客户端消息的响应，要转发回去
    bool ConsumeProbeId(uint32_t id)
    {
        std::lock_guard<std::mutex> lock(probes_mutex);
        return outstanding_probes.erase(id) > 0;
    }

    // 轮询索引
    std::atomic<size_t> rr_index{0};

    // 客户端粘性路由用的哈希环（按后端地址）
    runtime::ConsistentHash affinity_ring_{64};
    size_t affinity_node_count_{0};

    // 所有后端的fd (用于区分消息时客户端来的还是后端来的)
    std::unordered_map<int, std::weak_ptr<Connection>> backend_fds;
    std::mutex backend_fds_mutex;

    // 客户端粘性路由：同一个 clientId 尽量落到同一个后端。
    //
    // 为什么需要：后端的幂等状态（TaskStore 的 claim 记录）是"按后端"生效的，
    // 同一客户端在多个后端之间来回跳，容易在 A 上判 Processing、在 B 上又新开一次。
    // 粘性路由让重试尽量命中同一后端，降低跨后端重复受理的概率。
    //
    // 为什么用一致性哈希：后端增减时只影响相邻一段客户端，不会全量重排。
    std::shared_ptr<Connection> pick_backend_for_client(uint64_t client_id)
    {
        std::lock_guard<std::mutex> lock(backends_mutex);
        if (backends.size() < 2) return nullptr;   // 单后端无需粘性

        // 后端集合变化时重建环（vnode 数小，重建成本可忽略）
        if (affinity_node_count_ != backends.size())
        {
            affinity_ring_ = runtime::ConsistentHash(64);
            for (const auto& b : backends) affinity_ring_.AddNode(b.addr);
            affinity_node_count_ = backends.size();
        }

        const std::string want = affinity_ring_.Get(std::to_string(client_id));
        for (auto& b : backends)
        {
            if (b.addr == want && b.healthy && b.conn && b.conn->isConnected())
            {
                b.request_count++;
                b.inflight++;
                return b.conn;
            }
        }
        return nullptr;   // 目标后端不健康 → 调用方回退到 least-inflight
    }

    // 选一个后端：健康 + 在途请求最少（least-inflight）；并列时按轮询起点取先遇到的
    //
    // 为什么不是纯轮询：轮询假设每个请求开销一样。但长 prompt 的请求会占住后端更久，
    // 纯轮询会把新请求继续压到已经堆积的后端上，p99 被拖长。
    // least-inflight 是 K8s 里 least_request 策略的简化版：
    // 用"当前在途数"近似"排队长度"，把新请求给最闲的那个。
    std::shared_ptr<Connection> pick_backend()
    {
        std::lock_guard<std::mutex> lock(backends_mutex);
        if (backends.empty()) return nullptr;

        const size_t n = backends.size();
        size_t best = n;
        for (size_t k = 0; k < n; ++k)
        {
            const size_t idx = (rr_index + k) % n;
            const auto& b = backends[idx];
            if (!b.healthy || !b.conn || !b.conn->isConnected()) continue;
            if (best == n || b.inflight < backends[best].inflight) best = idx;
        }
        if (best == n) return nullptr;   // 全部不健康

        rr_index = (best + 1) % n;       // 下次从它后面开始，天然公平
        backends[best].request_count++;
        backends[best].inflight++;
        return backends[best].conn;
    }

    // 后端回包（终态）时归还：在途 -1。找不到就忽略，绝不抛。
    void release_backend(const std::shared_ptr<Connection>& conn)
    {
        if (!conn) return;
        std::lock_guard<std::mutex> lock(backends_mutex);
        for (auto& b : backends)
        {
            if (b.conn == conn)
            {
                if (b.inflight > 0) b.inflight--;
                return;
            }
        }
    }

    // 全局令牌桶（可选）。nullptr = 关闭。
    // 每连接桶防单点超速，全局桶防"多开连接"绕过；代价是不公平。
    // TokenBucket 内部自带锁，可跨线程直接使用。
    std::unique_ptr<TokenBucket> global_bucket;

    // 尝试从全局桶取一个令牌；未启用时恒为 true
    bool allowGlobal(double now_sec)
    {
        if (!global_bucket) return true;
        return global_bucket->tryAcquire(now_sec);
    }

    // 统计指标
    struct Metrics
    {
        std::atomic<uint64_t> total_requests{0}; // 客户端请求总数
        std::atomic<uint64_t> forwarded{0}; // 成功转发数
        std::atomic<uint64_t> no_backend{0}; // 请求因没有健康后端的数量
        std::atomic<uint64_t> backend_responses{0}; // 后端相应数
        std::atomic<uint64_t> pending_timeouts{0}; // pending表超时数
        std::atomic<uint64_t> unknown_responses{0}; // 未知相应 (没人等的相应)
        std::atomic<uint64_t> dropped_client_gone{0}; // 客户端已经断开 (响应到了但客户端断了)
        std::atomic<uint64_t> rate_limited{0}; // 客户端被每连接令牌桶拦下的次数
        std::atomic<uint64_t> global_rate_limited{0}; // 被网关全局令牌桶拦下的次数
    };
    Metrics metrics;

    void fail_backend(const std::shared_ptr<Connection>& failed_conn) 
    {
        if (!failed_conn) return;

        std::vector<std::pair<std::shared_ptr<Connection>, uint32_t>> failed;
        {
            std::lock_guard<std::mutex> lock(pending_mutex);
            for (auto it = pending.begin(); it != pending.end();) 
            {
                auto backend = it->second.backend_conn.lock();
                if (backend && backend == failed_conn) 
                {
                    if (auto client = it->second.client_conn.lock())
                        failed.emplace_back(client, it->second.original_id);
                    it = pending.erase(it);
                } 
                else ++it;
            }
        }
        for (auto& entry : failed)
            entry.first->sendResponse(MyMessage{MyType::ERROR_RESP, entry.second, "BACKEND_DISCONNECTED"});
    }

    // 检查地址是否已经链接
    bool has_addr(const std::string& addr)
    {
        std::lock_guard<std::mutex> lock(backends_mutex);
        for (auto& e : backends) if (e.addr == addr) return true;
        return false;
    }
};
