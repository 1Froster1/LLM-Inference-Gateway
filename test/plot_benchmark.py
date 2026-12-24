#!/usr/bin/env python3
import json
from pathlib import Path
import sys
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib import font_manager

directory=Path(sys.argv[1])
available={font.name for font in font_manager.fontManager.ttflist}
for font in ('Microsoft YaHei','Noto Sans CJK SC','SimHei','DejaVu Sans'):
    if font in available:
        plt.rcParams['font.family']=font
        break
plt.rcParams.update({'font.size':10,'axes.spines.top':False,'axes.spines.right':False,
                     'axes.titleweight':'bold','axes.unicode_minus':False})
rows={r['case']:r for r in json.loads((directory/'summary.json').read_text())}
short=[rows[f'short_c{i}'] for i in (1,2,3)]
x=[0,1,2]
labels=['1 并发','2 并发','3 并发']
fig,axes=plt.subplots(2,2,figsize=(11,6.2),layout='constrained')
for ax,field,title,unit in [(axes[0,0],'completed_rps','成功请求吞吐','请求 / 秒'),
                            (axes[0,1],'output_tokens_per_s','总输出吞吐','Token / 秒')]:
    values=[r[field] for r in short]
    bars=ax.bar(x,values,color=['#a6b8da','#7199dc','#315fc1'],width=.55)
    ax.bar_label(bars,fmt='%.2f',padding=4)
    ax.set_ylim(0,max(values)*1.23);ax.set_xticks(x,labels);ax.set_title(title);ax.set_ylabel(unit)
    ax.set_axisbelow(True);ax.grid(axis='y',alpha=.18)
for ax,field,title,scale,unit in [(axes[1,0],'latency','单请求总耗时',1000,'秒'),
                                  (axes[1,1],'ttft','首 Token 延迟',1,'毫秒')]:
    for delta,q,color,hatch in [(-.16,'p50','#315fc1',''),(.16,'p95','#b7c6df','//')]:
        values=[r[f'{field}_{q}_ms']/scale for r in short]
        bars=ax.bar([p+delta for p in x],values,width=.3,label=q.upper(),color=color,hatch=hatch)
        ax.bar_label(bars,fmt='%.2f' if scale==1000 else '%.0f',padding=3,fontsize=8)
    ax.set_xticks(x,labels);ax.set_ylim(0,ax.get_ylim()[1]*1.15);ax.set_title(title);ax.set_ylabel(unit)
    ax.set_axisbelow(True);ax.grid(axis='y',alpha=.18);ax.legend(frameon=False,ncol=2,loc='upper left')
fig.suptitle('C++ 网关 + Qwen3.5-9B：并发 1 / 2 / 3 对比',fontsize=15,fontweight='bold')
fig.supxlabel('约 524 输入 Token + 固定 128 输出 Token；每档 24 个请求；本机闭环压测',fontsize=9)
fig.savefig(directory/'throughput-latency.png',dpi=160,facecolor='white')
fig.savefig(directory/'throughput-latency.svg',facecolor='white')
plt.close(fig)
samples=[json.loads(line) for line in (directory/'samples.jsonl').read_text().splitlines()]
burst=[s for s in samples if s.get('case')=='burst_13' and 'active' in s]
fig,ax=plt.subplots(figsize=(10,3.2),layout='constrained')
start=burst[0]['time']
t=[s['time']-start for s in burst]
ax.step(t,[s['queue'] for s in burst],where='post',color='#d18a22',label='排队请求',lw=2)
ax.step(t,[s['active'] for s in burst],where='post',color='#315fc1',label='执行请求',lw=2)
ax.axhline(9,color='#d18a22',ls=':',alpha=.45);ax.axhline(3,color='#315fc1',ls=':',alpha=.45)
ax.set(xlabel='突发测试经过时间 / 秒',ylabel='请求数',ylim=(-.3,10.5),yticks=[0,3,6,9],
       title='13 个请求同时到达：3 个执行 + 9 个排队，1 个返回 429')
ax.legend(frameon=False,ncol=2,loc='upper right');ax.grid(alpha=.15)
fig.savefig(directory/'admission-burst.png',dpi=160,facecolor='white')
plt.close(fig)
