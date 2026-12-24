# 压测复现

先验证网关准入：

```bash
python3 test/gateway_concurrency.py
```

真实模型测试使用已安装的 vllm_env Python，依赖 aiohttp 与 transformers。保持网关 3 个执行位、9 个等待位，确认无其他推理流量，指定当前网关 PID：

```bash
python3 -u test/benchmark_gateway.py --gateway-pid <当前网关PID> --model-path /path/to/local/model
```

密钥优先从 LLM_GATEWAY_BENCH_KEY 环境变量读取；未设置时读取指定网关进程的环境，仅供同一用户本机执行。密钥和请求正文不会写入结果。默认结果目录按 UTC 时间生成。

测试包含：3 请求预热；13 请求同时到达；24 个请求的并发 1/2/3 对比（约 512 输入、固定 128 输出 Token）；12 个请求的较长输入并发 3（约 2048 输入、固定 256 输出 Token）；3 请求的恢复检查。输出强制达到 Token 上限，关闭 thinking。

报告生成：`python3 test/benchmark_report.py <结果目录>`。图表生成需要 matplotlib：`python3 test/plot_benchmark.py <结果目录>`。结果目录由压测脚本输出；运行结果不纳入源码仓库。采样 P95 不代表长期 SLA 或接近 98K 上下文时的表现。

该脚本目前针对 Qwen3.5-9B、98304 上下文配置；其他模型请先调整模型与上下文断言。需要 NVIDIA GPU 与 nvidia-smi。请仅对授权且空闲的服务执行真实压测。
