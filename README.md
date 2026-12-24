# LLM Inference Gateway

一个使用 C++20 实现的轻量级 LLM 推理网关。它位于 Agent、Web 应用或 SDK 与 vLLM 推理服务之间，对外提供 OpenAI 与 Anthropic 兼容的 HTTP 接口，对内负责鉴权、请求准入、排队、转发、健康检查和可观测性。

## 系统架构

```mermaid
flowchart LR
    C["客户端 / Agent / SDK"] -->|"HTTP: OpenAI 或 Anthropic 请求"| P["HTTPS 反向代理<br/>可选"]
    P --> G

    subgraph Gateway["LLM Inference Gateway"]
        G["HTTP 接入层"] --> A["鉴权<br/>Bearer / x-api-key"]
        A --> R["路由与请求校验<br/>/v1/chat/completions<br/>/v1/messages"]
        R --> Q["准入控制<br/>默认 3 个活跃请求 + 9 个 FIFO 排队位"]
        Q --> X["上游转发与 SSE/JSON 中继"]
        H["健康检查<br/>每 5 秒探测 /health"] --> M["健康状态缓存"]
        O["Prometheus 指标<br/>/metrics"]
    end

    X -->|"保留路径和响应字节流"| V["vLLM 后端"]
    V -->|"JSON 或 SSE"| X
    M --> G
```

## 请求生命周期

1. 客户端向 `POST /v1/chat/completions` 或 `POST /v1/messages` 发送请求。
2. 网关验证 `Authorization: Bearer <key>` 或 `x-api-key`，未授权请求返回 `401`。
3. 已认证请求进入准入控制：默认同时最多执行 3 个推理请求（可通过 `LLM_GATEWAY_MAX_INFLIGHT` 调整），其余最多 9 个请求按 FIFO 等待；队列已满时返回 `429`。
4. 网关以原路径把请求转给 vLLM，并实时中继 JSON 或 SSE 响应；不会在请求中注入 `Authorization`。
5. 独立健康探针周期性访问 vLLM `GET /health`；`GET /healthz`、`GET /health` 和 `GET /metrics` 不占推理槽位。

## 支持的接口

| 路径 | 兼容协议 | 说明 |
| --- | --- | --- |
| `POST /v1/chat/completions` | OpenAI | 透传 JSON 或流式 SSE 响应 |
| `POST /v1/messages` | Anthropic | 透传 JSON 或流式 SSE 响应 |
| `GET /healthz`、`GET /health` | 健康检查 | 返回缓存的 vLLM 连通状态 |
| `GET /metrics` | Prometheus | 暴露并发、队列、后端状态与请求结果指标 |

## 构建与运行

```bash
mkdir -p build
g++ -std=c++20 -O2 -Wall -Wextra -Werror -pthread gateway/main.cpp -o build/llm_gateway
```

首次运行时创建本地配置。实际配置已被 Git 忽略，只有示例文件会提交：

```bash
cp config/gateway.env.example config/gateway.env
chmod 600 config/gateway.env
# 编辑 config/gateway.env，填入真实的 LLM_GATEWAY_API_KEYS
set -a
source config/gateway.env
set +a
./build/llm_gateway 127.0.0.1 8080 8000
```

命令格式：

```text
./build/llm_gateway <vllm-ip> [listen-port] [vllm-port] [max-inflight]
```

默认监听端口为 `8080`，默认 vLLM 端口为 `8000`。当 vLLM 不在同一台主机时，将第一个参数替换为其 IPv4 地址。

## 配置

配置示例见 [config/gateway.env.example](config/gateway.env.example)。

| 环境变量 | 默认值 | 用途 |
| --- | ---: | --- |
| `LLM_GATEWAY_API_KEYS` | 必填 | 逗号分隔的访问密钥列表 |
| `LLM_GATEWAY_MAX_INFLIGHT` | 3 | 最大同时执行的推理请求数，正整数，范围 1–65535；可选位置参数优先于环境变量 |
| `LLM_GATEWAY_QUEUE_CAPACITY` | 9 | 最大等待请求数，正整数，范围 1–65535 |
| `LLM_GATEWAY_QUEUE_TIMEOUT_MS` | 60000 | 请求在队列中的最长等待时间 |
| `LLM_GATEWAY_TOTAL_TIMEOUT_MS` | 300000 | 从请求就绪到响应完成的总时限 |
| `LLM_GATEWAY_FIRST_BYTE_TIMEOUT_MS` | 30000 | 连接、上传与等待 vLLM 首字节的时限 |
| `LLM_GATEWAY_CLIENT_TIMEOUT_MS` | 15000 | 读取客户端请求及写回响应块的时限 |

## 安全与部署

- 不要提交 `config/gateway.env`、`.env` 或任何真实密钥；仓库已通过 `.gitignore` 保护这些文件。
- 网关本身提供明文 HTTP。部署到不可信网络时，请放在 HTTPS 反向代理之后。
- 对外暴露前应限制 `GET /metrics` 的访问，并将 vLLM 放在可信内网。
- systemd 部署模板见 [config/llm-gateway.service.example](config/llm-gateway.service.example)。生产环境建议将配置放在 `/etc/llm-gateway/gateway.env` 并设置为 `0600`。

## 相关文档

- [网关运行与接口说明](gateway/README.md)
- [环境变量模板](config/gateway.env.example)
- [systemd 服务模板](config/llm-gateway.service.example)

## Qt 可视化监控台

已加入基于 Qt 6 Widgets 的桌面监控界面，支持状态圆环、趋势图、来源 IP 排行、请求详情与流式推理测试。构建、启动及监控接口说明见 [ui/README.md](ui/README.md)。

## 验证与开发

Linux 完整构建需要 C++20 编译器、CMake、pthread、pkg-config 与 jsoncpp；Qt 监控台额外需要 Qt 6 Widgets、Network、Charts。Ubuntu 示例：

```bash
sudo apt install build-essential cmake ninja-build pkg-config libjsoncpp-dev qt6-base-dev qt6-base-dev-tools libqt6charts6-dev
cmake -S . -B build/qt-check -G Ninja -DBUILD_GATEWAY_CONSOLE=ON
cmake --build build/qt-check -j2
python3 test/gateway_concurrency.py
python3 test/monitor_integration.py
```

模拟测试使用临时端口和测试密钥，不需要真实 vLLM。Qt 连接测试见 [ui/README.md](ui/README.md)，真实模型压测见 [benchmarks/README.md](benchmarks/README.md)。`base/`、`tcp/`、`http/`、`log/`、`timer/` 及 `static/`、`files/` 保留基础网络库与 webserver 演示；独立推理网关入口为 `gateway/main.cpp`。

源码仓库不包含运行配置、压测原始记录、安装包和第三方运行库。根据模板在本机创建配置，勿提交真实 API Key、客户端 IP、请求记录或本机地址。
