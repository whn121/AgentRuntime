# K8s 真实部署记录（2026-12-01）

> 这是真跑过的记录，不是"理论上可以"。
> 环境：WSL2 Ubuntu 24.04 + Docker 29.1.3 + k3d v5.9.0 + k3s v1.30.4

## 1. 最终状态

| 组件 | 状态 |
|---|---|
| 集群 | ✅ 1 节点 Ready（k3d-dev-server-0） |
| redis | ✅ 1/1 Running |
| mysql | ✅ 1/1 Running |
| gateway | ✅ 2/2 Running |
| backend | ✅ 3/3 Running（坑 4 已修复） |

命令（在节点内执行，宿主没装 kubectl）：

```bash
docker exec k3d-dev-server-0 kubectl -n agent-runtime get pods
```

## 2. 踩到的四个坑（按出现顺序）

### 坑 1：sandbox 镜像拉不到

```
FailedCreatePodSandBox: failed to get sandbox image "rancher/mirrored-pause:3.6":
dial tcp 199.59.149.236:443: i/o timeout
```

**原因**：containerd 需要 `pause` 镜像做 sandbox，默认从 docker.io 拉，国内不通。
**解决**：给 k3s 写 `/etc/rancher/k3s/registries.yaml`，把 docker.io 指向 `https://docker.m.daocloud.io`，然后重启节点。

```yaml
mirrors:
  docker.io:
    endpoint:
      - "https://docker.m.daocloud.io"
```

**面试说法**：containerd 的镜像拉取走的是节点上的 registries 配置，不是宿主 docker 的 daemon.json——两者是两套。

### 坑 2：多副本注册 key 冲突

```
[Backend] registration ownership conflict: services:backend_service:node-8001
```

**原因**：注册 key 用了**端口**做唯一标识（`node-8001`），K8s 里 3 个副本同端口 → 互相覆盖。
**修复**：key 改成 `bind_host + port`（K8s 里 bind_host 是 Pod IP，天然唯一）。

```cpp
key_("services:backend_service:" + Config::instance().bind_host + "-" + std::to_string(port))
```

**面试说法**：本地单机跑不出这个 bug，多副本一部署就暴露——"用端口当唯一标识"在容器编排里是错的。

### 坑 3：liveness 探针误杀启动中的容器

```
Readiness probe failed: dial tcp 10.42.0.9:8001: connect: connection refused
```

**原因**：backend 启动时要先连 Redis/MySQL、注册（可能重试几十秒），这期间端口还没监听；
liveness 探针（TCP 8001）把它当成"死"了，反复重启。
**修复**：给 liveness 加 `initialDelaySeconds: 60`、`failureThreshold: 5`；更规范的做法是加 `startupProbe`。

**面试说法**：liveness 和 readiness 的语义不同——readiness 失败只是不接流量，liveness 失败会重启容器。
启动慢的服务必须给 startProbe 或足够的 initialDelay。

### 坑 4（已修复）：注册 owner key 多副本共享

```
[Backend] registration ownership conflict: services:backend_service:10.42.0.18-8001
（连续重试 15 次仍冲突）
```

**现象**：同一 Pod 反复注册失败，即使加了 30 秒重试也过不了。
**推测原因**：Pod IP 会被复用——上一个 Pod 用 `.18` 注册的 key 在 TTL 内被新 Pod 复用，token 不同 → 冲突；
或者 `renew()` 每次生成新 token，导致自己和自己冲突。
**真正的根因**：`owner_key_` 仍然只用端口（`backend:owners:node-8001`），3 个副本共用同一个 owner key，
互相判定"被别人占用"，所以永远注册不上。

**修法**（两处）：

1. `owner_key_` 也加上 host：`backend:owners:<host>-<port>`；
2. token 改成由地址派生（`std::hash(address)`），同一 (host,port) 重启后 token 不变，
   不会把自己的旧租约当成"他人"。

修完后 **3/3 Running**。

**这条要留着**——面试官问"你部署遇到过什么问题"，这是最好的素材：**一个只有多副本+Pod 重建才会出现的竞争**。

## 3. 这次部署证明了什么

- 清单能 apply、Service/Deployment 能创建、Pod 能调度、探针能工作；
- 镜像能通过私有构建 + containerd 导入进集群；
- 多副本部署暴露了单机测不出的设计问题。

## 4. 还没做

- 坑 4 的修复（需要改 registration 协议）；
- HPA 没验证（需要 metrics-server）；
- 集群目前只是单节点，不是多节点调度。

## 5. 清理

```bash
k3d cluster stop dev      # 停止，保留数据
k3d cluster delete dev    # 删除
```
