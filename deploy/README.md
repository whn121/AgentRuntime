# 部署说明（v2）

> 这份目录是给面试看的"工程证据"：能跑、有取舍、有局限说明。

## 1. 本地 compose

```bash
docker compose -f deploy/docker-compose.yml up --build
```

起 5 个容器：mysql、redis、backend1、backend2、gateway。
gateway 监听 8080，客户端连它。

**验证**：
```bash
docker ps                          # 5 个容器都 Up
docker compose logs -f gateway     # 看到 service discovery / forward 日志
```

## 2. minikube

```bash
minikube start --cpus=4 --memory=6g
minikube addons enable metrics-server

# 在 minikube 的 docker 里构建镜像
eval $(minikube docker-env)
docker build -f deploy/gateway.Dockerfile -t agent-gateway:v1 .
docker build -f deploy/backend.Dockerfile -t agent-backend:v1 .

# 依赖：redis 和 mysql 先用最简单的单实例（生产用云服务或 operator）
kubectl apply -f deploy/k8s/10-namespace-secret.yaml
kubectl -n agent-runtime create deployment redis --image=redis:7-alpine
kubectl -n agent-runtime expose deployment redis --port=6379
kubectl -n agent-runtime create deployment mysql --image=mysql:8.0
kubectl -n agent-runtime set env deployment/mysql MYSQL_ROOT_PASSWORD=root123 MYSQL_DATABASE=agent_runtime MYSQL_USER=agent MYSQL_PASSWORD=agent123
kubectl -n agent-runtime expose deployment mysql --port=3306

kubectl apply -f deploy/k8s/20-backend.yaml
kubectl apply -f deploy/k8s/30-gateway.yaml
kubectl apply -f deploy/k8s/40-hpa.yaml
```

**验证清单**（每一项面试都能讲）：

| 命令 | 证明什么 |
|---|---|
| `kubectl -n agent-runtime get pods` | 3 个 backend + 2 个 gateway 就绪 |
| `kubectl -n agent-runtime delete pod <backend>` | 滚动自愈，服务不中断 |
| `kubectl -n agent-runtime scale deploy/agent-backend --replicas=5` | 水平扩容 |
| `kubectl -n agent-runtime rollout status deploy/agent-gateway` | 滚动更新 |
| `kubectl -n agent-runtime get hpa` | CPU 到 70% 自动扩 |

## 3. 这份部署对应的 JD 关键词

- K8s / Docker / 云原生 ✅
- Deployment / Service / ConfigMap / Secret / 探针 / HPA ✅
- 滚动更新、副本数、资源 request/limit ✅
- 服务发现（Redis 注册 + 静态兜底）✅

## 4. 局限（主动说，别等人问）

- MySQL/Redis 是单实例，没有高可用；生产要用云数据库或 operator；
- 探针用的是 TCP，不是 HTTP 健康检查（因为还没实现 `/health`）；
- HPA 基于 CPU，而 IO 密集型服务更适合用 QPS/队列长度（需要 Prometheus Adapter）；
- 镜像里带了 `-dev` 包，体积没压到最小。
