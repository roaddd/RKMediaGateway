#!/usr/bin/env python3
"""通过分析工具CLI和结果文件验证时间线、格式与N/A契约，不访问私有类。"""
import array
import csv
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name('analyze_diagnostics.py')

class AnalysisContract(unittest.TestCase):
    """固定字面量素材作为独立真值，不用实现函数计算预期。"""

    def fixture(self, root):
        """创建40ms、48kHz双声道原始MIC和16kHz单声道线性输出。"""
        (root/'summary.txt').write_text('sample_rate=48000\ncapture_channels=2\nmic_channel=0\n'
            'capture_frames=1920\nrender_accepted_frames=1920\nrun_begin_us=1000000\n'
            'result=0\ndiagnostics=1\nplayback_channels=2\n', encoding='utf-8')
        (root/'capture_raw.pcm').write_bytes(b'\xd0\x07\x00\x00'*1920)
        (root/'capture_aec.pcm').write_bytes(b'\xe8\x03'*1920)
        (root/'render_reference.pcm').write_bytes(b'\x00'*7680)
        (root/'capture_linear_16k.f32le').write_bytes(array.array('f', [0.125]*640).tobytes())
        with (root/'timing.csv').open('w', newline='') as stream:
            writer = csv.writer(stream)
            writer.writerow(['direction','first_sample_index','frames','channels','capture_pts_us',
                             'call_begin_us','call_end_us','apm_begin_us','apm_end_us','processing_mode','xruns'])
            for index, begin, end in [(0,1000000,1020000),(960,1020000,1040000)]:
                for direction, channels in [('capture',2),('processed',1),('render',2)]:
                    writer.writerow([direction,index,960,channels,index//48*1000,begin,end,end,end+500,1,0])
        with (root/'aec_blocks.csv').open('w', newline='') as stream:
            writer = csv.writer(stream)
            writer.writerow(['capture_first_sample','capture_pts_us','block_index','processing_mode',
                             'apm_begin_us','apm_end_us','linear_valid','linear_first_sample','linear_frames'])
            for index in range(4):
                writer.writerow([index*480,index*10000,index%2,1,1020000,1020500,1,index*160,160])
        (root/'aec_metrics.csv').write_text('timestamp_us,capture_first_sample,processing_mode,native_sampled_us,'
            'delay_ms,erl_db,erle_db,residual_echo_likelihood,divergent_fraction\n'
            '1020500,0,1,1020400,80,N/A,12,N/A,N/A\n', encoding='utf-8')

    def test_report_preserves_time_formats_and_missing_metrics(self):
        """关联采样索引，不把16kHz中间输出误读成48kHz，也不把N/A改成0。"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root)
            output = root/'analysis'
            result = subprocess.run([sys.executable,str(SCRIPT),str(root),'--output-dir',str(output)],
                                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            self.assertEqual(result.returncode,0,result.stderr.decode())
            with (output/'timeline.csv').open() as stream:
                rows = list(csv.DictReader(stream))
            self.assertEqual(len(rows),2)
            self.assertEqual(float(rows[0]['raw_rms']),2000.0)
            self.assertEqual(float(rows[0]['processed_rms']),1000.0)
            self.assertEqual(float(rows[0]['linear_rms_s16_scale']),4096.0)
            self.assertEqual(rows[0]['delay_ms'], '80')
            self.assertEqual(rows[0]['erl_db'], 'N/A')
            self.assertIn('N/A',(output/'report.html').read_text(encoding='utf-8'))
            self.assertTrue((output/'raw_mic.wav').exists())

    def test_invalid_mapping_fails_before_output_creation(self):
        """错把原始48kHz采样索引当作16kHz文件位置时必须报错。"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root)
            mapping = root/'aec_blocks.csv'
            mapping.write_text(mapping.read_text().replace(',1,160,160', ',1,480,160'))
            output = root/'analysis'
            result = subprocess.run([sys.executable,str(SCRIPT),str(root),'--output-dir',str(output)],
                                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            self.assertNotEqual(result.returncode,0)
            self.assertFalse(output.exists())

    def test_residual_score_is_not_converted_to_echo_power_percentage(self):
        """分数按原值输出，报告不能将0.75解释成剩余75%的回声音量。"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root)
            source = root/'aec_metrics.csv'
            source.write_text(source.read_text().replace(',12,N/A,N/A', ',12,0.75,N/A'))
            output = root/'analysis'
            result = subprocess.run([sys.executable,str(SCRIPT),str(root),'--output-dir',str(output)],
                                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            self.assertEqual(result.returncode,0,result.stderr.decode())
            with (output/'timeline.csv').open() as stream:
                data = list(csv.DictReader(stream))
            self.assertEqual(data[0]['residual_echo_likelihood'],'0.75')
            self.assertIn('不是回声音量',(output/'report.html').read_text(encoding='utf-8'))

    def test_existing_report_is_not_overwritten(self):
        """复测不得覆盖旧报告。"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root)
            output = root/'analysis'
            output.mkdir()
            sentinel = output/'report.html'
            sentinel.write_text('keep')
            result = subprocess.run([sys.executable,str(SCRIPT),str(root),'--output-dir',str(output)],
                                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            self.assertNotEqual(result.returncode,0)
            self.assertEqual(sentinel.read_text(),'keep')

    def test_device_and_performance_snapshots_keep_units_and_unknowns(self):
        """设备延迟、状态时刻、进程CPU和诊断队列不能混为算法指标。"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root)
            (root/'capture_timing.csv').write_text('capture_first_sample,query_begin_us,query_end_us,state,'
                'delay_valid,delay_frames,delay_us,available_frames,buffer_frames,timestamp_valid,status_timestamp_us,xruns\n'
                '0,1020001,1020002,2,1,240,5000,240,3840,0,N/A,0\n'
                '960,1040001,1040002,2,0,-1,N/A,0,3840,0,N/A,0\n')
            (root/'performance.csv').write_text('timestamp_us,capture_first_sample,process_cpu_valid,'
                'process_cpu_one_core_percent,queue_depth_on_submit,queue_high_watermark,processing_wall_us,processing_cpu_us\n'
                '1020500,0,0,N/A,2,3,500,200\n')
            output = root/'analysis'
            result = subprocess.run([sys.executable,str(SCRIPT),str(root),'--output-dir',str(output)],
                                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            self.assertEqual(result.returncode,0,result.stderr.decode())
            with (output/'timeline.csv').open() as stream:
                data = list(csv.DictReader(stream))
            self.assertEqual(data[0]['capture_delay_us'], '5000')
            self.assertEqual(data[1]['capture_delay_us'], 'N/A')
            self.assertEqual(data[0]['capture_status_timestamp_us'], 'N/A')
            self.assertEqual(data[0]['process_cpu_one_core_percent'], 'N/A')
            self.assertEqual(data[0]['diagnostic_queue_depth'], '2')

    def test_missing_linear_blocks_are_not_stitched_as_continuous_wav(self):
        """无参考旁路仍有块映射，但没有虚构的线性音频或连续WAV。"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.fixture(root)
            (root/'capture_linear_16k.f32le').write_bytes(b'')
            mapping = root/'aec_blocks.csv'
            data = None
            with mapping.open() as stream:
                reader = csv.DictReader(stream)
                fields = reader.fieldnames
                data = list(reader)
            with mapping.open('w', newline='') as stream:
                writer = csv.DictWriter(stream,fieldnames=fields)
                writer.writeheader()
                for row in data:
                    row.update(linear_valid='0',linear_first_sample='N/A',linear_frames='0')
                    writer.writerow(row)
            output = root/'analysis'
            result = subprocess.run([sys.executable,str(SCRIPT),str(root),'--output-dir',str(output)],
                                    stdout=subprocess.PIPE,stderr=subprocess.PIPE)
            self.assertEqual(result.returncode,0,result.stderr.decode())
            self.assertFalse((output/'linear_16k.wav').exists())

if __name__ == '__main__':
    unittest.main()
