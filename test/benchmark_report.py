#!/usr/bin/env python3
"""Produce a reviewable report and CSV from benchmark_gateway.py output."""
import csv
import json
from pathlib import Path
import sys

def main(directory):
    directory=Path(directory)
    summary=json.loads((directory/'summary.json').read_text())
    config=json.loads((directory/'configuration.json').read_text())
    final=json.loads((directory/'final_health.json').read_text())
    fields=list(summary[0])
    with (directory/'summary.csv').open('w',newline='') as f:
        writer=csv.DictWriter(f,fieldnames=fields)
        writer.writeheader();writer.writerows(summary)
    lines=[
        '# 网关 + vLLM 首轮压力测试', '',
        f"测试开始（UTC）：{config['started_utc']}", '',
        f"GPU：{config['gpu']}",
        f"模型：{config['model']}；上下文上限：98304；网关：3 个执行、9 个排队。", '',
        '## 方法与范围', '',
        '- 先运行隔离的准入测试，再测真实模型。',
        '- 测试通过网关 8080 端口，以 HTTP SSE 获取流式输出；所有请求输入均不同，避免相同长前缀缓存带来的虚高。',
        '- 并发 1/2/3 使用闭环负载：请求完成后立即补发，维持目标并发。',
        '- 固定 temperature=0，关闭 thinking，并使用 ignore_eos 强制生成到指定 Token 上限，便于比较计算负载；不代表自然提前结束请求的性能。',
        '- 输入目标为消息正文 Token 数，实际输入另含聊天模板开销，以 vLLM 返回的 usage 为准。',
        '- TTFT 为客户端发出请求至首个非空文本增量，包含网关排队、预填充和网络时间；总耗时到流结束。',
        '- 完成 RPS 只统计完整成功响应；429 单独计数，不计入成功吞吐。输出 Token/s 为成功请求的总输出 Token 数除以整组墙钟时间。',
        '- 压测程序与网关运行于同一台服务器，属于本机链路测试，未包含外部网络；各稳态档位只有 24 或 12 个样本，P95 为探索性结果。',
        '- 本轮没有接近 98K 的长上下文请求、万连接测试或长时间稳定性测试。', '',
        '## 测试结果', '',
        '| 测试 | 并发 | 成功/总数 | 429 | 实际输入 P50 | 输出 P50 | 完成 RPS | 输出 Token/s | 总耗时 P50/P95（秒） | TTFT P50/P95（毫秒） |',
        '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|']
    def f(value,digits=2):
        return '—' if value is None else f'{value:.{digits}f}'
    for r in summary:
        lines.append(f"| {r['case']} | {r['concurrency']} | {r['success']}/{r['requests']} | {r['rejected_429']} | {f(r['input_tokens_p50'],0)} | {f(r['output_tokens_p50'],0)} | {f(r['completed_rps'])} | {f(r['output_tokens_per_s'])} | {f(r['latency_p50_ms']/1000)}/{f(r['latency_p95_ms']/1000)} | {f(r['ttft_p50_ms'],1)}/{f(r['ttft_p95_ms'],1)} |")
    lines+=['','## 准入与资源','',
            '| 测试 | 执行峰值 | 排队峰值 | GPU 显存峰值 MiB | GPU 利用率峰值 | 网关 RSS 峰值 MiB | 网关线程/FD 峰值 | KV 抢占增量 |',
            '|---|---:|---:|---:|---:|---:|---:|---:|']
    for r in summary:
        lines.append(f"| {r['case']} | {r['peak_active']} | {r['peak_queue']} | {f(r['peak_gpu_used_mib'],0)} | {f(r['peak_gpu_util_pct'],0)}% | {f(r['peak_gateway_rss_mib'])} | {r['peak_gateway_threads']}/{r['peak_gateway_fds']} | {r['preemptions']:.0f} |")
    lookup={r['case']:r for r in summary}
    if 'short_c3' in lookup:
        ratio=lookup['short_c3']['completed_rps']/lookup['short_c1']['completed_rps']
        lines+=['','## 结论','',f'- 相同短请求下，3 并发的完成吞吐为单并发的 {ratio:.2f} 倍。']
    if 'burst_13' in lookup:
        r=lookup['burst_13']
        lines.append(f"- 13 请求同时发起：{r['success']} 成功，{r['rejected_429']} 个 429，执行峰值 {r['peak_active']}，排队峰值 {r['peak_queue']}。")
    lines += [f"- 结束时：vLLM={final['health']}，活跃={final['active']}，排队={final['queue']}。", '',
              '资源数据为采样峰值（网关状态约 100 ms、GPU 约 1 秒采样），不代表无遗漏的硬件峰值。', '',
              '原始数据：`requests.jsonl`（逐请求）、`samples.jsonl`（资源与队列采样）、`summary.json`、`summary.csv`、`configuration.json`、`final_health.json`。未保存密钥或请求正文。']
    (directory/'report.md').write_text('\n'.join(lines)+'\n')
    print(directory/'report.md')

if __name__=='__main__':
    main(sys.argv[1])
