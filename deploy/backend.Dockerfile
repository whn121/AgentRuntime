# 与 gateway 同构；只编译 backend 目标，镜像更小
FROM ubuntu:24.04 AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake git \
    libhiredis-dev libmysqlclient-dev libcurl4-openssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build -j"$(nproc)" --target AgentRuntimeBackend

FROM ubuntu:24.04

RUN apt-get update && apt-get install -y --no-install-recommends \
    libhiredis-dev libmysqlclient-dev libcurl4-openssl-dev ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY --from=build /src/build/AgentRuntimeBackend /usr/local/bin/AgentRuntimeBackend

RUN useradd -r -u 10001 appuser
USER appuser

EXPOSE 8001
ENTRYPOINT ["/usr/local/bin/AgentRuntimeBackend"]
CMD ["--port=8001"]
