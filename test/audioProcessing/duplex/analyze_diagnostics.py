#!/usr/bin/env python3
"""分析独立双工结果，生成统一时间线、静态图和WAV；仅使用Python标准库。

不修改原始证据，不启动录放，不计算双讲ERLE或自动判定近端人声质量。
"""
import argparse
import array
import csv
import html
import math
from pathlib import Path
import sys
import wave


def samples(path, code):
    """按文件明确的小端格式读入，拒绝不完整采样和非有限float。"""
    values = array.array(code)
    data = path.read_bytes()
    if len(data) % values.itemsize:
        raise ValueError('incomplete PCM sample: ' + path.name)
    values.frombytes(data)
    if sys.byteorder != 'little':
        values.byteswap()
    if code == 'f' and (values.itemsize != 4 or any(not math.isfinite(x) for x in values)):
        raise ValueError('invalid float32 linear audio')
    return values


def rows(path):
    """读取CSV记录，缺失文件交由调用方明确区分旧版与诊断模式。"""
    with path.open(encoding='utf-8', newline='') as stream:
        return list(csv.DictReader(stream))


def rms(values):
    """总RMS包含底噪和近端声音，不是回声功率或ERLE。"""
    return math.sqrt(sum(x*x for x in values)/len(values)) if values else 0.0


def write_wav(path, values, rate, floating=False):
    """创建单声道S16试听文件，不归一化；float仅为试听做限幅量化，原文件保持不变。"""
    output = array.array('h', (max(-32768, min(32767, round(x*32768))) for x in values)) if floating else array.array('h', values)
    if sys.byteorder != 'little':
        output.byteswap()
    with path.open('xb') as target:
        with wave.open(target, 'wb') as stream:
            stream.setnchannels(1)
            stream.setsampwidth(2)
            stream.setframerate(rate)
            stream.writeframes(output.tobytes())


def load_experiment(folder):
    """先完整校验格式、归档连续性及线性映射，再允许创建报告目录。"""
    config = dict(line.split('=', 1) for line in (folder/'summary.txt').read_text(encoding='utf-8').splitlines() if '=' in line)
    rate = int(config['sample_rate'])
    channels = int(config['capture_channels'])
    mic = int(config['mic_channel'])
    if rate not in (8000,16000,32000,48000) or channels not in (1,2) or not 0 <= mic < channels:
        raise ValueError('invalid capture format')
    raw_all = samples(folder/'capture_raw.pcm', 'h')
    raw = raw_all[mic::channels]
    processed = samples(folder/'capture_aec.pcm', 'h')
    if len(raw_all) % channels or len(raw) != int(config['capture_frames']) or len(processed) != len(raw):
        raise ValueError('capture/processed length does not match summary')
    render = samples(folder/'render_reference.pcm', 'h')
    if len(render) != int(config['render_accepted_frames']) * int(config['playback_channels']):
        raise ValueError('render length does not match summary')
    timing = rows(folder/'timing.csv')
    captures = [r for r in timing if r['direction']=='capture']
    outputs = [r for r in timing if r['direction']=='processed']
    for records, expected_channels in ((captures, channels), (outputs, 1)):
        expected = 0
        for record in records:
            frames = int(record['frames'])
            if int(record['first_sample_index']) != expected or frames != rate//50 or int(record['channels']) != expected_channels:
                raise ValueError('capture timeline gap or invalid 20ms format')
            if int(record['call_end_us']) < int(record['call_begin_us']):
                raise ValueError('reversed call interval')
            expected += frames
        if expected != len(raw):
            raise ValueError('timeline does not cover all capture samples')
    linear = array.array('f')
    mapping = []
    metrics = []
    if config.get('diagnostics') == '1':
        linear = samples(folder/'capture_linear_16k.f32le', 'f')
        mapping = rows(folder/'aec_blocks.csv')
        metrics = rows(folder/'aec_metrics.csv')
        if len(mapping) != len(outputs)*2:
            raise ValueError('linear mapping must include each capture 10ms block, even unavailable ones')
        position = 0
        for index, block in enumerate(mapping):
            if int(block['capture_first_sample']) != index*(rate//100):
                raise ValueError('linear mapping capture index gap')
            valid = block['linear_valid']
            if valid == '1':
                if int(block['linear_first_sample']) != position or int(block['linear_frames']) != 160:
                    raise ValueError('linear file position is not continuous in 16kHz samples')
                if block['processing_mode'] != '1':
                    raise ValueError('bypass block must not claim valid linear output')
                position += 160
            elif valid != '0' or block['linear_first_sample'] != 'N/A' or block['linear_frames'] != '0':
                raise ValueError('unavailable linear block must use N/A and zero length')
        if position != len(linear):
            raise ValueError('linear mapping/file length mismatch')
    return config, raw, processed, outputs, linear, mapping, metrics


def make_timeline(config, raw, processed, outputs, linear, mapping, metrics):
    """用采样索引关联同一处理调用；跨采样率只用明确映射，不猜声学对齐。"""
    timeline = []
    begin = int(config['run_begin_us'])
    metric_rows = sorted(metrics, key=lambda row: int(row['timestamp_us']))
    metric_index = 0
    latest = None
    for index, record in enumerate(outputs):
        first, frames = int(record['first_sample_index']), int(record['frames'])
        middle = []
        blocks = mapping[index*2:index*2+2]
        for block in blocks:
            if block['linear_valid'] == '1':
                offset = int(block['linear_first_sample'])
                middle.extend(x*32768 for x in linear[offset:offset+160])
        # 只关联此前已归档的低频观测，不使用未来快照，不把保持值伪装为逐帧测量。
        while metric_index < len(metric_rows) and int(metric_rows[metric_index]['timestamp_us']) <= int(record['apm_end_us']):
            latest = metric_rows[metric_index]
            metric_index += 1
        joined = {name: 'N/A' for name in ('metrics_timestamp_us','native_sampled_us','delay_ms','erl_db',
                                          'erle_db','residual_echo_likelihood','divergent_fraction')}
        if latest is not None and record['processing_mode'] == latest['processing_mode']:
            joined['metrics_timestamp_us'] = latest['timestamp_us']
            for name in joined:
                if name != 'metrics_timestamp_us':
                    joined[name] = latest[name]
        timeline.append(dict(elapsed_ms=(int(record['apm_end_us'])-begin)/1000,
            first_sample_index=first, capture_pts_us=record['capture_pts_us'],
            apm_begin_us=record['apm_begin_us'], apm_end_us=record['apm_end_us'],
            processing_mode=record['processing_mode'], raw_rms=rms(raw[first:first+frames]),
            processed_rms=rms(processed[first:first+frames]),
            linear_rms_s16_scale=rms(middle) if len(middle)==320 else 'N/A', **joined))
    return timeline


def level_plot(timeline):
    """绘制同一接口调用关联的电平包络；缺失线性块断开曲线，绝不补零。"""
    width, height = 1000, 260
    duration = max(float(r['elapsed_ms']) for r in timeline) if timeline else 1
    content = ['<svg viewBox="0 0 1080 310" role="img" aria-label="AEC电平时间线">']
    for db in (0,-20,-40,-60,-80):
        y = 15-db/90*height
        content.append('<path d="M60 %.1f H1060" stroke="#ddd"/><text x="5" y="%.1f">%ddBFS</text>'%(y,y,db))
    for field, color in (('raw_rms','#c44141'),('linear_rms_s16_scale','#a07000'),('processed_rms','#1565c0')):
        segment = []
        for record in timeline:
            value = record[field]
            if value == 'N/A':
                if segment: content.append('<polyline fill="none" stroke="%s" points="%s"/>'%(color,' '.join(segment)))
                segment = []
                continue
            db = max(-90, min(0,20*math.log10(max(float(value),1e-9)/32768)))
            segment.append('%.1f,%.1f'%(60+float(record['elapsed_ms'])/max(duration,1)*width,15-db/90*height))
        if segment: content.append('<polyline fill="none" stroke="%s" points="%s"/>'%(color,' '.join(segment)))
    content.append('<text x="60" y="305">0s</text><text x="960" y="305">%.2fs</text></svg>'%(duration/1000))
    return ''.join(content)


MONITOR_FIELDS = ('capture_query_begin_us','capture_query_end_us','capture_pcm_state',
    'capture_delay_us','capture_status_timestamp_us','capture_xruns','diagnostic_queue_depth',
    'diagnostic_queue_high_watermark','process_cpu_one_core_percent','process_cpu_query_us',
    'performance_record_us','processing_cpu_us')


def join_monitors(folder, timeline):
    """设备快照按采集索引精确关联；低频性能观测保留来源时间，不冒充逐帧新测量。"""
    capture_file = folder/'capture_timing.csv'
    performance_file = folder/'performance.csv'
    captures = {}
    performance = rows(performance_file) if performance_file.exists() else []
    performance.sort(key=lambda row: int(row['timestamp_us']))
    current = None
    cursor = 0
    if capture_file.exists():
        for item in rows(capture_file):
            key = int(item['capture_first_sample'])
            if key in captures or int(item['query_end_us']) < int(item['query_begin_us']):
                raise ValueError('duplicate capture snapshot or reversed query interval')
            captures[key] = item
        if set(captures) != {int(r['first_sample_index']) for r in timeline}:
            raise ValueError('capture timing must cover every archived capture period')
    for record in timeline:
        record.update({name:'N/A' for name in MONITOR_FIELDS})
        item = captures.get(int(record['first_sample_index']))
        if item:
            record.update(capture_query_begin_us=item['query_begin_us'],capture_query_end_us=item['query_end_us'],
                capture_pcm_state=item['state'],capture_xruns=item['xruns'],
                capture_delay_us=item['delay_us'] if item['delay_valid']=='1' else 'N/A',
                capture_status_timestamp_us=item['status_timestamp_us'] if item['timestamp_valid']=='1' else 'N/A')
        while cursor < len(performance) and int(performance[cursor]['timestamp_us']) <= int(record['apm_end_us']):
            current = performance[cursor]
            cursor += 1
        if current:
            record.update(diagnostic_queue_depth=current['queue_depth_on_submit'],
                diagnostic_queue_high_watermark=current['queue_high_watermark'],
                process_cpu_one_core_percent=current['process_cpu_one_core_percent'] if current['process_cpu_valid']=='1' else 'N/A',
                process_cpu_query_us=current.get('process_cpu_query_us','N/A'),
                performance_record_us=current['timestamp_us'])
            # 单次CPU耗时只在对应的处理块上有效，不能把上秒的耗时填给所有新帧。
            if current['capture_first_sample'] == str(record['first_sample_index']):
                record['processing_cpu_us'] = current['processing_cpu_us']


def main():
    """只创建全新分析目录；错误返回非零，保留原始证据用于排障。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('result_dir', type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    args = parser.parse_args()
    try:
        if args.output_dir.exists():
            raise ValueError('output directory must not exist')
        config, raw, processed, outputs, linear, mapping, metrics = load_experiment(args.result_dir)
        timeline = make_timeline(config,raw,processed,outputs,linear,mapping,metrics)
        join_monitors(args.result_dir,timeline)
        args.output_dir.mkdir(parents=False, exist_ok=False)
        with (args.output_dir/'timeline.csv').open('x', newline='', encoding='utf-8') as stream:
            writer = csv.DictWriter(stream, fieldnames=['elapsed_ms','first_sample_index','capture_pts_us',
                'apm_begin_us','apm_end_us','processing_mode','raw_rms','processed_rms','linear_rms_s16_scale',
                'metrics_timestamp_us','native_sampled_us','delay_ms','erl_db','erle_db',
                'residual_echo_likelihood','divergent_fraction']+list(MONITOR_FIELDS))
            writer.writeheader()
            writer.writerows(timeline)
        write_wav(args.output_dir/'raw_mic.wav',raw,int(config['sample_rate']))
        write_wav(args.output_dir/'processed_mic.wav',processed,int(config['sample_rate']))
        complete = bool(mapping) and all(b['linear_valid']=='1' for b in mapping)
        if complete:
            write_wav(args.output_dir/'linear_16k.wav',linear,16000,True)
        table = '<p>没有算法快照：旧版或未开启诊断。</p>'
        if metrics:
            keys = list(metrics[0])
            table = '<table><tr>'+''.join('<th>'+html.escape(k)+'</th>' for k in keys)+'</tr>'
            table += ''.join('<tr>'+''.join('<td>'+html.escape(row[k])+'</td>' for k in keys)+'</tr>' for row in metrics)+'</table>'
        report = '<!doctype html><html lang="zh-CN"><meta charset="utf-8"><title>AEC诊断报告</title>'
        report += '<style>body{font:16px sans-serif;max-width:1200px;margin:24px auto}svg{width:100%}table{border-collapse:collapse}td,th{border:1px solid #ccc;padding:5px}</style>'
        report += '<h1>AEC诊断报告</h1><p>结果码：'+html.escape(config.get('result','N/A'))+'</p>'
        report += '<p>红：原始MIC；黄：线性中间输出；蓝：最终输出。横轴为处理调用完成时间。电平是总RMS，不是ERLE。</p>'
        report += level_plot(timeline)
        report += '<p>线性数据是16kHz，原始/最终是配置采样率；带宽和算法延迟不同，曲线只按处理块关联，不证明逐采样对齐。</p>'
        report += '<p>线性试听文件：'+('已生成（仅做S16限幅量化，未归一化）。' if complete else '未生成：存在不可用块，不能拼接缺口伪装连续音频。')+'</p>'
        report += '<p>timeline.csv的指标为此前最近一次低频观测的保持值，不是逐帧新测量；必须同时看metrics_timestamp_us和native_sampled_us。</p>'
        report += '<p>采集延迟是查询时设备中的积压，不是已返回MIC块的ADC年龄；ALSA状态时间戳也不保证是ADC首样本时刻。</p>'
        report += '<p>timeline.csv另含采集状态及低频队列/CPU观测。进程CPU按一核100%计，可超过100%；实际查询时间单列，不等于AEC CPU。历史文件未包含这些观测时显示N/A。</p>'
        report += '<p>audio_events.csv只记录包装层超时/复位和XRUN恢复。AEC3内部Render Buffer Events目前不可用；没有自动声明Converged。XRUN不能换算为确切丢失帧数。</p>'
        report += '<p>residual_echo_likelihood是0～1残余回声检测分数，不是回声音量、dB或剩余回声百分比。启动预热、静音、低信噪比和双讲会影响判断；不设通用合格阈值，必须结合参考有效性、ERLE和录音。</p>'
        report += '<p>双讲时必须听近端语音，不能以总电平下降自动判通过。N/A表示底层未提供，不是0。</p>'+table+'</html>'
        (args.output_dir/'report.html').write_text(report,encoding='utf-8')
        print('[OK] validated capture archive; report='+str(args.output_dir/'report.html'))
        print('[INFO] linear_valid_blocks=%d/%d; acoustic quality requires manual inspection'%(
            sum(b['linear_valid']=='1' for b in mapping),len(mapping)))
        return 0
    except (OSError,ValueError,KeyError,OverflowError) as error:
        print('[ERROR] analysis failed: '+str(error),file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
