#!/usr/bin/env python3
"""通过命令行检查真实 PCM 格式校验；validate-only 不打开声卡或创建输出。"""
import pathlib
import os
import csv
import subprocess
import sys
import tempfile
import threading
import time
import unittest


PROGRAM = str(pathlib.Path(sys.argv.pop(1)).resolve())


class CommandLineContract(unittest.TestCase):
    """输入来自已知长度的原始 PCM，不模拟工程内的采集或播放模块。"""

    def test_diagnostics_preflight_does_not_access_devices(self):
        """诊断可在无声卡环境预检，不创建结果或算法对象。"""
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / 'diagnostics'
            result = subprocess.run([PROGRAM, '--mode', 'capture', '--diagnostics',
                                     '--duration', '1', '--output-dir', str(output), '--validate-only'],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertFalse(output.exists())

    def test_diagnostics_bypass_has_no_fabricated_linear_audio(self):
        """旁路时中间文件为空，逐块映射保留缺失状态，指标写N/A而不是0。"""
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / 'diag-capture'
            result = subprocess.run([PROGRAM, '--mode', 'capture', '--capture-device', 'null',
                                     '--diagnostics', '--duration', '1', '--output-dir', str(output)],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertEqual((output/'capture_linear_16k.f32le').stat().st_size, 0)
            with (output/'aec_blocks.csv').open() as stream:
                blocks = list(csv.DictReader(stream))
            self.assertEqual(len(blocks), 100)
            self.assertEqual(blocks[-1]['capture_first_sample'], '47520')
            self.assertTrue(all(row['linear_valid'] == '0' and row['linear_first_sample'] == 'N/A' for row in blocks))
            with (output/'aec_metrics.csv').open() as stream:
                metrics = list(csv.DictReader(stream))
            self.assertTrue(metrics)
            self.assertTrue(all(row['delay_ms'] == 'N/A' and row['erle_db'] == 'N/A' for row in metrics))
            self.assertTrue(all(row['residual_echo_likelihood'] == 'N/A' for row in metrics))
            with (output/'capture_timing.csv').open() as stream:
                capture = list(csv.DictReader(stream))
            self.assertEqual(len(capture),50)
            self.assertEqual(capture[-1]['capture_first_sample'],'47040')
            self.assertTrue(all(int(row['query_end_us']) >= int(row['query_begin_us']) for row in capture))
            self.assertTrue((output/'performance.csv').exists())
            self.assertTrue((output/'audio_events.csv').exists())

    def test_paced_capture_exports_cpu_intervals_without_physical_device(self):
        """通过ALSA file/FIFO按20ms送入已知PCM，验证低频CPU区间而不打开物理声卡。"""
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            fifo = root/'capture.fifo'
            os.mkfifo(str(fifo))
            config = root/'alsa.conf'
            config.write_text('pcm.fixture { type file slave.pcm { type null } '
                              'file "/dev/null" infile "'+str(fifo)+'" format "raw" }\n')
            output = root/'paced-capture'

            def supply():
                with fifo.open('wb', buffering=0) as stream:
                    for _ in range(100):
                        stream.write(b'\x00\x01\x00\x02'*960)
                        time.sleep(.02)

            writer = threading.Thread(target=supply,daemon=True)
            writer.start()
            result = subprocess.run([PROGRAM,'--mode','capture','--capture-device','fixture','--diagnostics',
                                     '--duration','2','--output-dir',str(output)],
                                    env=dict(os.environ,ALSA_CONFIG_PATH=str(config)),
                                    stdout=subprocess.PIPE,stderr=subprocess.PIPE,timeout=10)
            writer.join(timeout=3)
            self.assertEqual(result.returncode,0,result.stderr.decode())
            self.assertFalse(writer.is_alive())
            self.assertEqual((output/'capture_raw.pcm').read_bytes(),b'\x00\x01\x00\x02'*96000)
            self.assertEqual((output/'capture_aec.pcm').read_bytes(),b'\x00\x01'*96000)
            with (output/'performance.csv').open() as stream:
                metrics = list(csv.DictReader(stream))
            self.assertGreaterEqual(len(metrics),2)
            self.assertEqual(metrics[0]['process_cpu_one_core_percent'],'N/A')
            self.assertEqual(metrics[1]['process_cpu_valid'],'1')
            self.assertGreaterEqual(float(metrics[1]['process_cpu_one_core_percent']),0)
            self.assertGreater(int(metrics[1]['process_cpu_query_us']),int(metrics[0]['process_cpu_query_us']))
            self.assertIn('diagnostic_queue_rejected_records=0\n',(output/'summary.txt').read_text())

    def test_aec_capture_archives_selected_mic_with_explicit_bypass(self):
        """没有参考时明确直通，输出严格等于原始录音选定声道，不伪造AEC质量。"""
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / "aec-capture"
            result = subprocess.run([PROGRAM, "--mode", "capture", "--capture-device", "null",
                                     "--aec", "on", "--mic-channel", "0", "--duration", "1",
                                     "--output-dir", str(output)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            raw = (output / "capture_raw.pcm").read_bytes()
            selected = b"".join(raw[i:i+2] for i in range(0, len(raw), 4))
            self.assertEqual(len(selected), 96000)
            self.assertEqual((output / "capture_aec.pcm").read_bytes(), selected)
            summary = (output / "summary.txt").read_text()
            self.assertIn("aec=on\n", summary)
            self.assertIn("aec_channels=1\n", summary)
            self.assertIn("bypass_no_reference_frames=50\n", summary)

    def test_validate_without_touching_devices_or_output(self):
        """有效双工配置可在没有声卡的环境预检。"""
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source = root / "voice.pcm"
            source.write_bytes(b"\x01\x00\x02\x00" * 48000)
            output = root / "new-result"
            result = subprocess.run([PROGRAM, "--input", str(source), "--output-dir", str(output),
                                     "--duration", "1", "--validate-only"],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertIn(b"aec=off", result.stdout)
            self.assertFalse(output.exists())

    def test_disabled_aec_preserves_each_selected_channel(self):
        """真实ALSA file采集提供左右不同的已知PCM，验证声道选择及关闭AEC后的精确输出。"""
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source = root / "capture.pcm"
            source.write_bytes(b"\x01\x02\x03\x04" * 48000)
            config = root / "alsa.conf"
            config.write_text('pcm.fixture { type file slave.pcm { type null } '
                              'file "/dev/null" infile "' + str(source) + '" format "raw" }\n')
            environment = dict(os.environ, ALSA_CONFIG_PATH=str(config))
            for channel, sample in [(0, b"\x01\x02"), (1, b"\x03\x04")]:
                output = root / ("channel-" + str(channel))
                result = subprocess.run([PROGRAM, "--mode", "capture", "--capture-device", "fixture",
                                         "--aec", "off", "--mic-channel", str(channel), "--duration", "1",
                                         "--output-dir", str(output)], env=environment,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                self.assertEqual((output / "capture_raw.pcm").read_bytes(), source.read_bytes())
                self.assertEqual((output / "capture_aec.pcm").read_bytes(), sample * 48000)

    def test_null_playback_archives_exactly_the_accepted_pcm(self):
        """经过真实播放模块及 ALSA null，输出引用与输入逐字节一致。"""
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source = root / "voice.pcm"
            expected = b"\x01\x00\x02\x00" * 48000
            source.write_bytes(expected)
            output = root / "playback-result"
            result = subprocess.run([PROGRAM, "--mode", "playback", "--playback-device", "null",
                                     "--input", str(source), "--output-dir", str(output), "--duration", "1"],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertEqual((output / "render_reference.pcm").read_bytes(), expected)
            self.assertEqual((output / "capture_raw.pcm").stat().st_size, 0)
            with (output / "timing.csv").open() as stream:
                rows = list(csv.DictReader(stream))
            self.assertEqual(len(rows), 50)
            self.assertEqual(rows[0]["first_sample_index"], "0")
            self.assertEqual(rows[-1]["first_sample_index"], "47040")
            self.assertEqual(rows[-1]["accepted_total"], "48000")
            self.assertEqual(rows[0]["ch0_peak"], "1")
            self.assertEqual(rows[0]["ch1_peak"], "2")
            self.assertTrue(all(row["frames"] == "960" and row["direction"] == "render" for row in rows))
            self.assertIn("result=0\n", (output / "summary.txt").read_text())

    def test_capture_only_uses_real_capture_module_without_input(self):
        """null 仅检验输出长度及控制流程，不代表麦克风质量。"""
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / "capture-result"
            result = subprocess.run([PROGRAM, "--mode", "capture", "--capture-device", "null",
                                     "--output-dir", str(output), "--duration", "1"],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertEqual((output / "capture_raw.pcm").stat().st_size, 192000)
            self.assertEqual((output / "render_reference.pcm").stat().st_size, 0)
            self.assertIn("capture_frames=48000\n", (output / "summary.txt").read_text())

    def test_invalid_inputs_fail_without_creating_output(self):
        """短文件、非完整块、容器、未知参数等均不能进入设备初始化。"""
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source = root / "voice.pcm"
            output = root / "new-result"
            base = [PROGRAM, "--input", str(source), "--output-dir", str(output),
                    "--duration", "1", "--validate-only"]
            for data in [b"\x00" * 3840, b"\x00" * 192001, b"RIFF" + b"\x00" * 191996]:
                source.write_bytes(data)
                result = subprocess.run(base, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"[ERROR]", result.stderr)
                self.assertFalse(output.exists())
            source.write_bytes(b"\x01\x00\x02\x00" * 48000)
            for extra in [["--rate", "44100"], ["--aec", "1"], ["--duration", "2"],
                          ["--capture-channels", "0"], ["--duration"], ["--mode", "unknown"]]:
                result = subprocess.run(base + extra, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(output.exists())

    def test_existing_output_is_never_overwritten(self):
        """拒绝已有目录和已有文件，保留原有证据。"""
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            output = root / "old-result"
            output.mkdir()
            sentinel = output / "capture_raw.pcm"
            sentinel.write_bytes(b"keep-evidence")
            result = subprocess.run([PROGRAM, "--mode", "capture", "--output-dir", str(output), "--validate-only"],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(sentinel.read_bytes(), b"keep-evidence")

    def test_device_failure_is_reported_and_summary_is_preserved(self):
        """无效设备不是成功测试；保留 result 和部分实验文件以便排障。"""
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / "failed-result"
            result = subprocess.run([PROGRAM, "--mode", "capture", "--capture-device", "rkmgw_nonexistent_pcm",
                                     "--output-dir", str(output), "--duration", "1"],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"[ERROR]", result.stderr)
            self.assertNotIn("result=0\n", (output / "summary.txt").read_text())


if __name__ == "__main__":
    unittest.main()
