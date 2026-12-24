#!/usr/bin/env python3
"""Real OpenAI SSE benchmark. Saves timings/usage/resources, never credentials or prompts."""
import argparse
import asyncio
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import random
import re
import subprocess
import time

import aiohttp
from transformers import AutoTokenizer


def percentile(values, q):
    values = sorted(values)
    if not values:
        return None
    position = (len(values)-1)*q
    lo, hi = math.floor(position), math.ceil(position)
    return values[lo]+(values[hi]-values[lo])*(position-lo)


def load_key(pid):
    key = os.environ.get('LLM_GATEWAY_BENCH_KEY')
    if key:
        return key
    for item in Path(f'/proc/{pid}/environ').read_bytes().split(b'\0'):
        if item.startswith(b'LLM_GATEWAY_API_KEYS='):
            return item.split(b'=',1)[1].decode().split(',')[0].strip()
    raise RuntimeError('Set LLM_GATEWAY_BENCH_KEY or supply a gateway PID accessible to your user')


def metrics_value(text, name):
    total = 0.0
    for line in text.splitlines():
        if line.startswith(name+'{') or line.startswith(name+' '):
            total += float(line.split()[-1])
    return total


async def main(args):
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=False)
    key = load_key(args.gateway_pid)
    headers = {'Authorization':'Bearer '+key}
    tokenizer = AutoTokenizer.from_pretrained(args.model_path, local_files_only=True)
    requests_file = (output/'requests.jsonl').open('w')
    samples_file = (output/'samples.jsonl').open('w')
    connector = aiohttp.TCPConnector(limit=32)
    timeout = aiohttp.ClientTimeout(total=300, sock_read=90)
    case_name = 'setup'
    collecting = True
    samples = []
    run_seed = int(time.time_ns())

    async with aiohttp.ClientSession(connector=connector, timeout=timeout, trust_env=False) as session:
        async def snapshot():
            async with session.get(args.url+'/admin/snapshot', headers=headers) as r:
                r.raise_for_status()
                return await r.json()

        async def upstream_metrics():
            async with session.get(args.upstream+'/metrics') as r:
                r.raise_for_status()
                return await r.text()

        baseline = await snapshot()
        assert baseline['max_inflight']==3 and baseline['capacity']==9
        assert baseline['active']==0 and baseline['queue']==0, 'Gateway is already busy'
        async with session.get(args.upstream+'/v1/models') as r:
            models = await r.json()
        assert any(m['id']==args.model and m.get('max_model_len')==98304 for m in models['data'])
        gpu_description = subprocess.check_output(['nvidia-smi','--query-gpu=name,memory.total,memory.used','--format=csv,noheader'], text=True).strip()
        (output/'configuration.json').write_text(json.dumps({
            'started_utc':datetime.now(timezone.utc).isoformat(), 'url':args.url,
            'upstream':args.upstream, 'model':args.model, 'gpu':gpu_description,
            'gateway_max_inflight':3, 'queue_capacity':9, 'max_model_len':98304,
            'seed':run_seed, 'load_generator':'same server; Python aiohttp; HTTP SSE',
            'sampling':{'temperature':0,'ignore_eos':True,'enable_thinking':False},
            'note':'Input target counts prompt content before chat-template overhead. Outputs forced to token limit; unique random inputs; closed-loop load.'
        },ensure_ascii=False,indent=2))

        async def monitor():
            previous_cpu = None
            previous_time = None
            next_gpu = 0
            gpu = {}
            while collecting:
                started = time.perf_counter()
                try:
                    snap = await snapshot()
                    sample = {'time':time.time(), 'case':case_name, 'active':snap['active'], 'queue':snap['queue'], 'health':snap['health']}
                    stat = Path(f'/proc/{args.gateway_pid}/stat').read_text().split(') ',1)[1].split()
                    cpu = (int(stat[11])+int(stat[12]))/os.sysconf('SC_CLK_TCK')
                    if previous_cpu is not None:
                        sample['gateway_cpu_pct'] = 100*(cpu-previous_cpu)/(started-previous_time)
                    previous_cpu, previous_time = cpu, started
                    sample['gateway_rss_mib'] = int(stat[21])*os.sysconf('SC_PAGE_SIZE')/1048576
                    sample['gateway_threads'] = int(stat[17])
                    sample['gateway_fds'] = len(list(Path(f'/proc/{args.gateway_pid}/fd').iterdir()))
                    if started >= next_gpu:
                        process = await asyncio.create_subprocess_exec('nvidia-smi',
                            '--query-gpu=utilization.gpu,memory.used','--format=csv,noheader,nounits',
                            stdout=asyncio.subprocess.PIPE,stderr=asyncio.subprocess.DEVNULL)
                        stdout,_ = await process.communicate()
                        util, mem = stdout.decode().strip().split(',')
                        gpu = {'gpu_util_pct':float(util), 'gpu_used_mib':float(mem)}
                        next_gpu = started+1
                        text = await upstream_metrics()
                        gpu['kv_cache_usage'] = metrics_value(text,'vllm:kv_cache_usage_perc')
                        gpu['vllm_running'] = metrics_value(text,'vllm:num_requests_running')
                        gpu['vllm_waiting'] = metrics_value(text,'vllm:num_requests_waiting')
                    sample.update(gpu)
                    samples.append(sample)
                    samples_file.write(json.dumps(sample)+'\n');samples_file.flush()
                except Exception as e:
                    samples_file.write(json.dumps({'time':time.time(),'case':case_name,'monitor_error':str(e)})+'\n')
                await asyncio.sleep(max(.01,.10-(time.perf_counter()-started)))

        def make_prompt(case, index, target):
            rng = random.Random(f'{run_seed}:{case}:{index}')
            text = f'Run {rng.getrandbits(64):016x}. Explain patterns in the following numeric records in English. '
            text += ' '.join(str(rng.randrange(100000,999999)) for _ in range(target))
            tokens = tokenizer.encode(text, add_special_tokens=False)[:target]
            return tokenizer.decode(tokens)

        async def request(case, index, prompt, output_tokens):
            start = time.perf_counter()
            result = {'case':case,'index':index,'status':0,'ok':False,'ttft_ms':None,
                      'duration_ms':None,'prompt_tokens':0,'completion_tokens':0,'done':False,'finish_reason':None}
            buffer = b''
            body = {'model':args.model,'messages':[{'role':'user','content':prompt}],
                    'max_tokens':output_tokens,'temperature':0,'stream':True,
                    'stream_options':{'include_usage':True},'ignore_eos':True,
                    'chat_template_kwargs':{'enable_thinking':False}}
            try:
                async with session.post(args.url+'/v1/chat/completions',json=body,headers=headers) as r:
                    result['status']=r.status
                    if r.status != 200:
                        result['error']=(await r.text())[:500]
                    else:
                        async for chunk in r.content.iter_any():
                            buffer += chunk
                            while b'\n' in buffer:
                                line,buffer = buffer.split(b'\n',1)
                                line=line.strip()
                                if not line.startswith(b'data:'):
                                    continue
                                payload=line[5:].strip()
                                if payload==b'[DONE]':
                                    result['done']=True
                                    continue
                                event=json.loads(payload)
                                if event.get('error'):
                                    result['error']=str(event['error'])[:500]
                                if event.get('usage'):
                                    result.update({k:event['usage'].get(k,0) for k in ('prompt_tokens','completion_tokens')})
                                for choice in event.get('choices',[]):
                                    delta=choice.get('delta',{})
                                    if result['ttft_ms'] is None and (delta.get('content') or delta.get('reasoning_content') or delta.get('reasoning')):
                                        result['ttft_ms']=(time.perf_counter()-start)*1000
                                    if choice.get('finish_reason'):
                                        result['finish_reason']=choice['finish_reason']
                        result['ok'] = result['done'] and result['ttft_ms'] is not None and 'error' not in result
            except Exception as e:
                result['error']=type(e).__name__+': '+str(e)
            result['duration_ms']=(time.perf_counter()-start)*1000
            if result['ok'] and result['completion_tokens']>1:
                result['mean_tpot_ms']=(result['duration_ms']-result['ttft_ms'])/(result['completion_tokens']-1)
            requests_file.write(json.dumps(result,ensure_ascii=False)+'\n');requests_file.flush()
            return result

        summaries = []
        async def run_case(name, concurrency, count, input_tokens, output_tokens, burst=False):
            nonlocal case_name
            until_idle = await snapshot()
            assert until_idle['active']==0 and until_idle['queue']==0, 'Unexpected overlapping workload'
            # Build prompts before the measured interval to exclude tokenizer CPU cost.
            prompts=[make_prompt(name,i,input_tokens) for i in range(count)]
            before=await upstream_metrics()
            case_name=name
            results=[]
            start=time.perf_counter()
            print(f'START {name}: concurrency={concurrency}, requests={count}, input~{input_tokens}, output={output_tokens}',flush=True)
            if burst:
                results=await asyncio.gather(*(request(name,i,prompts[i],output_tokens) for i in range(count)))
            else:
                jobs=iter(range(count))
                async def worker():
                    for i in jobs:
                        results.append(await request(name,i,prompts[i],output_tokens))
                        if len(results)%6==0:
                            print(f'PROGRESS {name}: {len(results)}/{count}',flush=True)
                await asyncio.gather(*(worker() for _ in range(concurrency)))
            elapsed=time.perf_counter()-start
            after=await upstream_metrics()
            ok=[r for r in results if r['ok']]
            timings=[r['duration_ms'] for r in ok]
            ttft=[r['ttft_ms'] for r in ok]
            relevant=[s for s in samples if s['case']==name]
            def peak(field):
                return max((s.get(field,0) for s in relevant),default=0)
            summary={'case':name,'concurrency':concurrency,'requests':count,'input_target_tokens':input_tokens,
                     'output_target_tokens':output_tokens,'success':len(ok),'rejected_429':sum(r['status']==429 for r in results),
                     'other_failures':sum(not r['ok'] and r['status']!=429 for r in results),
                     'elapsed_s':elapsed,'completed_rps':len(ok)/elapsed,
                     'output_tokens_per_s':sum(r['completion_tokens'] for r in ok)/elapsed,
                     'input_tokens_p50':percentile([r['prompt_tokens'] for r in ok],.5),
                     'output_tokens_p50':percentile([r['completion_tokens'] for r in ok],.5),
                     'latency_p50_ms':percentile(timings,.5),'latency_p95_ms':percentile(timings,.95),
                     'ttft_p50_ms':percentile(ttft,.5),'ttft_p95_ms':percentile(ttft,.95),
                     'tpot_p50_ms':percentile([r['mean_tpot_ms'] for r in ok if 'mean_tpot_ms' in r],.5),
                     'peak_active':peak('active'),'peak_queue':peak('queue'),
                     'peak_gpu_used_mib':peak('gpu_used_mib'),'peak_gpu_util_pct':peak('gpu_util_pct'),
                     'peak_gateway_rss_mib':peak('gateway_rss_mib'),'peak_gateway_threads':peak('gateway_threads'),
                     'peak_gateway_fds':peak('gateway_fds'),'peak_gateway_cpu_pct':peak('gateway_cpu_pct'),
                     'peak_kv_cache_usage':peak('kv_cache_usage'),
                     'preemptions':metrics_value(after,'vllm:num_preemptions_total')-metrics_value(before,'vllm:num_preemptions_total')}
            summaries.append(summary)
            (output/'summary.json').write_text(json.dumps(summaries,ensure_ascii=False,indent=2))
            print('RESULT '+json.dumps(summary,ensure_ascii=False),flush=True)
            case_name='cooldown'
            await asyncio.sleep(.3)
            return summary

        monitor_task=asyncio.create_task(monitor())
        try:
            warmup=await run_case('warmup',3,3,512,32)
            assert warmup['success']==3, 'Warmup failed; stop benchmark'
            burst=await run_case('burst_13',13,13,512,64,burst=True)
            assert burst['success']==12 and burst['rejected_429']==1 and burst['peak_active']==3 and burst['peak_queue']==9, 'Unexpected real-service admission behavior'
            for concurrency in (1,2,3):
                result=await run_case(f'short_c{concurrency}',concurrency,24,512,128)
                assert result['success']==24, 'Steady-state workload failed; stop increasing load'
            result=await run_case('medium_c3',3,12,2048,256)
            assert result['success']==12
            await run_case('recovery_c1',1,3,512,128)
        finally:
            collecting=False
            await monitor_task
            requests_file.close();samples_file.close()
        final=await snapshot()
        (output/'final_health.json').write_text(json.dumps({k:final[k] for k in ('health','active','queue','max_inflight','capacity')},indent=2))
        print('FINISHED '+str(output),flush=True)


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--url',default='http://127.0.0.1:8080')
    parser.add_argument('--upstream',default='http://127.0.0.1:8000')
    parser.add_argument('--model',default='Qwen3.5-9B')
    parser.add_argument('--model-path',required=True,help='Local tokenizer/model directory')
    parser.add_argument('--gateway-pid',type=int,required=True)
    parser.add_argument('--output',default='benchmarks/results/run-'+datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ'))
    asyncio.run(main(parser.parse_args()))
