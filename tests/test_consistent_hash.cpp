#include "Common/ConsistentHash.h"

#include <cstdio>
#include <map>
#include <string>

namespace {
int g_failures = 0;
#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("CHECK failed: %s (line %d)\n", #cond, __LINE__);  \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)
}  // namespace

int main()
{
    runtime::ConsistentHash ring;

    // 空环
    CHECK(ring.Get("req-1").empty());

    ring.AddNode("gw-a");
    ring.AddNode("gw-b");
    ring.AddNode("gw-c");

    // 同一个 key 必须稳定映射到同一个节点
    const std::string first = ring.Get("req-42");
    for (int i = 0; i < 100; ++i) CHECK(ring.Get("req-42") == first);
    CHECK(!first.empty());

    // 分布要大致均匀（1000 个 key，每个节点至少 15%）
    std::map<std::string, int> dist;
    for (int i = 0; i < 1000; ++i) dist[ring.Get("key-" + std::to_string(i))]++;
    CHECK(dist.size() == 3);
    for (auto& kv : dist) CHECK(kv.second > 150);

    // 移除一个节点：只影响它自己那部分 key
    std::map<std::string, std::string> before;
    for (int i = 0; i < 200; ++i)
    {
        const std::string k = "k" + std::to_string(i);
        before[k] = ring.Get(k);
    }
    ring.RemoveNode("gw-b");

    int moved = 0;
    for (auto& kv : before)
    {
        const std::string now = ring.Get(kv.first);
        if (now != kv.second) ++moved;
        CHECK(now != "gw-b");
    }
    // 一致性哈希：只应迁移到 gw-b 的那部分（约 1/3），不该全量重排
    std::printf("remapped=%d/200\n", moved);
    CHECK(moved > 20 && moved < 150);

    if (g_failures == 0) std::printf("consistent_hash: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
