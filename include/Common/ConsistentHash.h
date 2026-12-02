#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace runtime
{
    // 一致性哈希环：把 key 稳定映射到某个节点。
    //
    // 用途：多网关部署时，让同一个 request_id 尽量落到同一个网关实例
    // （粘性路由），避免"查结果要跨实例"。
    //
    // 为什么不用取模：节点增减时取模会让几乎所有 key 重新映射；
    // 一致性哈希只影响相邻的一段 key（虚拟节点让分布更均匀）。
    class ConsistentHash
    {
    public:
        // vnodes：每个物理节点在环上的虚拟节点数，越大分布越均匀、内存越多
        explicit ConsistentHash(int vnodes = 150) : vnodes_(vnodes > 0 ? vnodes : 1) {}

        void AddNode(const std::string& node)
        {
            for (int i = 0; i < vnodes_; ++i)
            {
                ring_[Hash(node + "#" + std::to_string(i))] = node;
            }
        }

        void RemoveNode(const std::string& node)
        {
            for (int i = 0; i < vnodes_; ++i)
            {
                ring_.erase(Hash(node + "#" + std::to_string(i)));
            }
        }

        // 找不到节点时返回空串
        std::string Get(const std::string& key) const
        {
            if (ring_.empty()) return {};
            const auto h = Hash(key);
            auto it = ring_.lower_bound(h);
            if (it == ring_.end()) it = ring_.begin();   // 环回
            return it->second;
        }

        std::size_t Size() const { return ring_.size(); }

    private:
        static uint64_t Hash(const std::string& s)
        {
            // std::hash<std::string>：标准库实现，分布比手写 FNV 更均匀
            return static_cast<uint64_t>(std::hash<std::string>{}(s));
        }

        int vnodes_;
        std::map<uint64_t, std::string> ring_;
    };
}  // namespace runtime
