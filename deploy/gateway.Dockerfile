# 多阶段构建：编译镜像只用来编译，运行镜像不带 gcc/cmake
# 好处：镜像从 ~1GB 降到 ~150MB，攻击面更小，拉取更快
FROM ubuntu:24.04 AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake git \
    libhiredis-dev libmysqlclient-dev libcurl4-openssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build -j"$(nproc)" --target AgentRuntimeGateway

FROM ubuntu:24.04

# 运行期只需要动态库；用 -dev 包保证库名在 24.04 上一定存在（后续可裁剪）
RUN apt-get update && apt-get install -y --no-install-recommends \
    libhiredis-dev libmysqlclient-dev libcurl4-openssl-dev ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /src/build/AgentRuntimeGateway /usr/local/bin/AgentRuntimeGateway

# 以非 root 运行：容器逃逸时影响面更小
RUN useradd -r -u 10001 appuser
USER appuser

EXPOSE 8080
ENTRYPOINT ["/usr/local/bin/AgentRuntimeGateway"]
CMD ["--port=8080", "--redis-host=redis", "--redis-port=6379"]
