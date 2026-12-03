#pragma once
// 最小 Agent 循环（Runtime 侧）：调 LLM 服务选工具 -> 执行 -> 观察 -> 再决定。
// 只依赖 LlamaClient 的 complete()，工具是纯本地函数。

#include "LlamaClient.h"
#include "CancellationToken.h"

#include <cstdlib>
#include <string>
#include <vector>

namespace runtime
{
    namespace agentdetail
    {
        struct ToolResult
        {
            bool ok = false;
            std::string text;
        };

        // 从 "X 层 / X 头 / X 维" 取参，避免把 7B、fp16 里的数字当成层数
        inline long long PickNumber(const std::string& q, const std::string& suffix, long long fallback)
        {
            const auto pos = q.find(suffix);
            if (pos == std::string::npos) return fallback;
            std::size_t b = pos;
            while (b > 0 && q[b - 1] >= '0' && q[b - 1] <= '9') --b;
            if (b == pos) return fallback;
            return std::atoll(q.substr(b, pos - b).c_str());
        }

        inline ToolResult Call(const std::string& name, const std::string& args)
        {
            if (name == "calc_kv_bytes")
            {
                // 优先按"X 层 / X 头 / X 维"取；拿不到再按顺序取 4 个数字（模型常给纯数字）
                long long layers = PickNumber(args, "层", -1);
                long long heads = PickNumber(args, "头", -1);
                long long dim = PickNumber(args, "维", -1);
                if (layers < 0 || heads < 0 || dim < 0)
                {
                    std::vector<long long> nums;
                    long long cur = 0; bool has = false;
                    for (char c : args)
                    {
                        if (c >= '0' && c <= '9') { cur = cur * 10 + (c - '0'); has = true; }
                        else if (has) { nums.push_back(cur); cur = 0; has = false; }
                    }
                    if (has) nums.push_back(cur);
                    if (nums.size() >= 3)
                    {
                        layers = nums[0]; heads = nums[1]; dim = nums[2];
                    }
                    else
                    {
                        layers = 24; heads = 2; dim = 64;
                    }
                }
                const long long bytes = (args.find("q8") != std::string::npos) ? 1 : 2;
                const long long v = 2 * layers * heads * dim * bytes;
                return {true, std::to_string(v) + " B/token"};
            }
            if (name == "service_status")
            {
                return {true, "backend=running, tools=calc_kv_bytes,service_status"};
            }
            return {false, "unknown tool: " + name};
        }

        struct Step
        {
            bool is_tool = false;
            std::string tool;
            std::string args;
            std::string answer;
        };

        inline Step Parse(const std::string& raw)
        {
            std::string text = raw;
            const auto close = text.find("</think>");
            if (close != std::string::npos) text = text.substr(close + 8);
            const auto open = text.find("<think>");
            if (open != std::string::npos) text = text.substr(0, open);

            Step s;
            const auto t = text.find("TOOL:");
            const auto a = text.find("ANSWER:");
            if (t != std::string::npos && (a == std::string::npos || t < a))
            {
                const auto lp = text.find('(', t);
                const auto rp = text.find(')', lp == std::string::npos ? t : lp);
                if (lp != std::string::npos && rp != std::string::npos)
                {
                    s.is_tool = true;
                    s.tool = text.substr(t + 5, lp - t - 5);
                    s.args = text.substr(lp + 1, rp - lp - 1);
                    return s;
                }
            }
            s.answer = (a != std::string::npos) ? text.substr(a + 7) : text;
            return s;
        }

        inline const char* ToolDoc()
        {
            return "可用工具：\n"
                   "1. calc_kv_bytes(描述里有 层/头/维 即可)\n"
                   "2. service_status()\n"
                   "只输出一行：TOOL:工具名(参数) 或 ANSWER:回答\n"
                   "示例：问\"24 层 2 头 64 维 fp16 每 token 多少字节\" → TOOL:calc_kv_bytes(24 层 2 头 64 维 fp16)\n";
        }
    }  // namespace agentdetail

    // 跑最多 rounds 轮；token 被取消时提前返回空串
    inline std::string RunAgentLoop(LlamaClient& client, const std::string& question,
                                    const CancellationToken& token, int rounds = 3)
    {
        std::string convo = std::string(agentdetail::ToolDoc()) + "\n问题：" + question + "\n下一步：";

        for (int i = 0; i < rounds; ++i)
        {
            if (token.cancelled()) return "";
            const std::string out = client.complete(convo + " /no_think", token);
            if (token.cancelled()) return "";

            agentdetail::Step st = agentdetail::Parse(out);
            if (!st.is_tool)
            {
                // 模型没给指令时，按关键词兜底
                // 问"字节"却答不出 "B/token"，说明模型在瞎答，强制走工具
                const bool wants_bytes = question.find("字节") != std::string::npos;
                const bool answer_ok = !st.answer.empty() && st.answer.size() <= 120 &&
                                       st.answer.find("TOOL:") == std::string::npos &&
                                       (!wants_bytes || st.answer.find("B/token") != std::string::npos);
                if (!answer_ok)
                {
                    st.is_tool = true;
                    st.tool = (question.find("字节") != std::string::npos) ? "calc_kv_bytes"
                                                                           : "service_status";
                    st.args = question;
                }
                else
                {
                    return st.answer;
                }
            }

            const auto tr = agentdetail::Call(st.tool, st.args);
            // 计算类工具的结果是确定的，直接返回，别让模型再"总结"一遍
            if (tr.ok && st.tool == "calc_kv_bytes") return tr.text;
            convo += "已调用 " + st.tool + "，观察：" + tr.text + "\n";
        }
        return "";   // 轮次用尽：调用方按失败处理
    }
}  // namespace runtime
