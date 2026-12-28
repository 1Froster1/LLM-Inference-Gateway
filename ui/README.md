# Qt 网关监控台

Qt 6 + C++ Widgets 桌面客户端，在服务器 Linux 桌面上开发、运行，通过 HTTP 访问网关。

## 构建

在项目根目录执行：

```bash
cmake -S . -B build/qt-check -G Ninja -DBUILD_GATEWAY_CONSOLE=ON
cmake --build build/qt-check --target llm_gateway gateway_console -j2
```

可执行文件：

- `build/qt-check/bin/llm_gateway`：带监控接口的新网关。
- `build/qt-check/bin/gateway_console`：Qt 桌面界面。

也可以只构建界面，不依赖原有服务器组件：

```bash
cmake -S ui -B build/console -G Ninja
cmake --build build/console -j2
```

Ubuntu 22.04 开发依赖：

```bash
sudo apt install build-essential cmake ninja-build qt6-base-dev qt6-base-dev-tools libqt6charts6-dev
```

## 启动

网关沿用原来的参数和环境变量。启动示例（按实际 vLLM 地址和端口调整）：

```bash
set -a
source config/gateway.env
set +a
./build/qt-check/bin/llm_gateway 127.0.0.1 8080 8000
```

请在服务器的图形桌面终端中启动 Qt 程序：

```bash
./build/qt-check/bin/gateway_console
```

首次启动地址为空。填写服务器地址（例如 `172.24.13.238:8080` 或 `https://gateway.example.com`）和已配置的网关 API Key，点击“连接”。省略协议时自动补全 `http://`；不支持在地址中附带接口路径、查询参数或登录凭据。只有客户端与网关在同一台机器时，才使用 `127.0.0.1`。普通 SSH 会话没有图形显示环境时，不能直接弹出窗口。

## 界面

- 圆环：活跃请求、排队深度、中继完成率、网关本次启动累计请求。
- 链路图：近期客户端 IP → C++ 网关 → vLLM 健康状态。
- 曲线：请求结束速率、队列深度（切换页签）、近期已结束请求的平均总耗时。
- IP 排行：最近最多 500 条记录的来源分布；点击柱条筛选列表。
- 请求表：来源 IP/端口、接口、状态、HTTP 状态码、排队和总耗时；支持 IP 子串或精确请求 ID 筛选。
- 详情侧栏：点击任意请求展开，显示到达时间、首字节时间和上游响应字节数。
- 推理测试：手动填入实际模型名称，支持 temperature、最大输出 Token 和 OpenAI SSE 流式回复。停止操作断开客户端连接，不保证上游同步取消计算。响应显示上限 2 MiB。

刷新默认每 2 秒，可调整为 1–30 秒。连接失败后保留最后数据并标记过期；地址和刷新操作不写入服务器配置。服务器地址（包含端口）和刷新间隔保存在 Qt 用户设置中，API Key 只保留在会话内存中，重开客户端需要重新填写。

## 监控接口

`GET /admin/snapshot`，使用现有 `Authorization: Bearer <key>` 或 `x-api-key` 鉴权。响应包含：

- 网关启动实例、上游地址、健康状态、活跃数、排队数与队列容量。
- 原有各类请求结果累计计数。
- 最多 500 条记录，按到达顺序倒序排列，容量满时优先淘汰旧的已结束记录；若全部记录仍在处理，新的请求不记录。
- 每条记录的 `id`、`ip`、`port`、`method`、`path`、`stage`、`outcome`、`status`、`accepted_ms`、`duration_ms`、`queue_ms`、`first_byte_ms`、`response_bytes`、`finished`。

不记录正文、密钥和 URL 查询参数。IP 是 socket 直接连接对端；不信任 `X-Forwarded-For`。反向代理后的地址会显示为代理 IP。

`first_byte_ms` 从网关接受连接到收到上游首字节，包含读取请求、排队和上游等待，不等于模型的首 Token 延迟。`response_bytes` 是网关收到的上游 HTTP 字节（含响应头），不代表 Token 数或已成功发给客户端的字节数。HTTP 状态未收到时为 0，首字节未收到时为 -1。

`completed` 沿用原有网关的“中继正常结束”语义，包含上游返回的 HTTP 4xx/5xx，所以圆环标记为“中继完成率”；这些 HTTP 错误在请求表中单独标红。监控接口、健康检查、模型列表和指标轮询不写入请求历史。

趋势只保留本次客户端会话中的采样，最多 1800 个点，显示最近 5 分钟。网关重启时清空曲线。网关请求历史保存在内存，重启清空，没有长期存储。详情暂不包含模型名、Token 统计或 GPU 指标。

接口使用与推理相同的 API Key 权限；能使用推理密钥的调用者也能读取请求元数据。跨不可信网络访问应沿用 HTTPS 反向代理或 SSH 隧道。

## 验证

```bash
python3 test/monitor_integration.py
```

测试使用临时端口、模拟 vLLM 和测试密钥，覆盖鉴权、真实 IP、分段 HTTP 状态、SSE、排队/超时、历史容量及离屏界面渲染，不需要实际模型服务。先按上面的完整项目构建命令生成两个程序。

离屏截图：

```bash
QT_QPA_PLATFORM=offscreen ./build/qt-check/bin/gateway_console --screenshot /tmp/gateway-console.png
```

可选参数：`--url http://host:port --connect` 自动连接，API Key 从 `LLM_GATEWAY_MONITOR_KEY` 环境变量读取；`--screenshot-delay 3000` 等待采样后截图；`--details` 展开最新请求。截图参数仅用于检查，不生成模拟业务数据。

## 小屏与全屏

支持 1024×768 屏幕，默认窗口按可用桌面尺寸调整；较矮窗口中监控页支持纵向滚动。右上角“全屏 F11”按钮或 F11 可切换全屏，Esc 退出全屏。宽度小于 1200 时，请求详情独立弹出，避免挤宽主窗口。启动时也可加 `--fullscreen`，或用 `--window-size 1024x700` 指定窗口尺寸。

## Windows 客户端准备

- 使用 Windows 版 Qt 6 和匹配的编译器独立构建 `ui` 目录；项目根目录还包含 Linux 网关，不适用于 Windows 客户端构建。
- MSVC 构建已为目标启用 `/utf-8`，避免中文源码编码问题。
- 并发容量从服务端 `max_inflight` 读取；旧接口未提供该字段时显示“容量未知”。
- 连接错误分别提示鉴权失败（401/403）、监控接口不存在（404）、其他 HTTP 错误、找不到服务器、拒绝连接、5 秒响应超时和 HTTPS 握手失败。404 不再一概判断为旧版网关。
- exe 发布时仍需携带匹配版本的 Qt 运行库与插件。HTTPS 需要可用的 TLS 后端和有效的服务端证书；程序不会忽略证书错误或自动跟随监控接口重定向。

连接与配置自动测试：

```bash
cmake -S ui -B build/console -G Ninja -DGATEWAY_CONSOLE_TESTS=ON
cmake --build build/console -j2
ctest --test-dir build/console --output-on-failure
```
