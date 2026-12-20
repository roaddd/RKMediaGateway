/**
 * @file webRTCDebug.cpp
 * @brief 实现 WebRTC 输出、会话和入站音频的调试统计命令。
 */
#include "webRTCDebug.h"

#include <algorithm>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "commonDef.h"
#include "debugCommandServer.h"
#include "logger.h"

namespace rkmedia {
namespace webrtc {

struct WebRtcDebugOutput {
    WebRtcStreamEndpoint *endpoint; /* 不拥有；注销前一直有效。 */
};

static std::mutex g_web_rtc_debug_mutex; /* 保护调试命令注册状态和输出列表。 */
static std::vector<WebRtcDebugOutput> g_web_rtc_debug_outputs; /* getWebRTC 查询的运行中输出。 */
static bool g_web_rtc_status_command_registered = false; /* getWebRTC shell 命令是否已注册。 */
static bool g_web_rtc_pli_test_command_registered = false; /* testWebRTCPLI shell 命令是否已注册。 */

/* 将 bool 值转换成调试命令里更直观的 yes/no 文本。 */
static const char *debug_bool_text(bool value)
{
    return value ? "yes" : "no";
}

/* 将最近事件距当前的间隔格式化为毫秒文本；未发生时显示 N/A。 */
static void debug_format_event_age(char *text, size_t textSize, bool valid, uint64_t valueMs)
{
    if (!text || textSize == 0) {
        return;
    }
    if (!valid) {
        snprintf(text, textSize, "%s", "N/A");
        return;
    }
    snprintf(text, textSize, "%llums", static_cast<unsigned long long>(valueMs));
}

/* 将同一条关键帧恢复链路的阶段耗时格式化；尚未形成完整链路时显示 N/A。 */
static void debug_format_keyframe_delay(char *text, size_t textSize, bool valid, uint64_t valueMs)
{
    if (!text || textSize == 0) {
        return;
    }
    if (!valid) {
        snprintf(text, textSize, "%s", "N/A");
        return;
    }
    snprintf(text, textSize, "%llums", static_cast<unsigned long long>(valueMs));
}

/* 将 WebRTC 音频编码类型转换成调试命令输出文本。 */
static const char *debug_audio_codec_text(WebRtcAudioCodec codec)
{
    switch (codec) {
    case WEBRTC_AUDIO_CODEC_NONE:
        return "none";
    case WEBRTC_AUDIO_CODEC_PCMA:
        return "PCMA";
    case WEBRTC_AUDIO_CODEC_PCMU:
        return "PCMU";
    case WEBRTC_AUDIO_CODEC_OPUS:
        return "OPUS";
    default:
        return "unknown";
    }
}

/*
 * 打印单路 WebRTC 输出总览。

 */
static void debug_print_output_overview(char *reply,
                                        size_t *offset,
                                        size_t index,
                                        const WebRtcStreamEndpointStats &stats)
{
    std::string listenText;

    listenText = "disabled";
    debug_command_reply_append(reply,
                               offset,
                               "output[%zu]\n"
                               "  name        : %s\n"
                               "  listen      : %s\n"
                               "  signaling   : mode=%s connected=%s stream=%s endpoint=%s\n"
                               "  running     : %s\n"
                               "  sessions    : %zu\n"
                               "  video_fps   : %u\n"
                               "  audio       : codec=%s rate=%u channels=%u\n",
                               index,
                               stats.name.c_str(),
                               listenText.c_str(),
                               "cloud",
                               debug_bool_text(stats.signalingConnected),
                               stats.streamId.c_str(),
                               stats.signalingEndpoint.c_str(),
                               debug_bool_text(stats.running),
                               stats.sessions.size(),
                               stats.videoFps,
                               debug_audio_codec_text(stats.audioCodec),
                               stats.audioSampleRate,
                               stats.audioChannels);
}

/* 打印媒体端点收到媒体帧和广播到 session 的统计。 */
static void debug_print_media_summary(char *reply,
                                      size_t *offset,
                                      const WebRtcStreamEndpointStats &stats)
{
    char pliAge[32] = {0};
    char idrRequestAge[32] = {0};
    char idrInputAge[32] = {0};
    char pliToRequest[32] = {0};
    char requestToInput[32] = {0};

    debug_format_event_age(pliAge,
                           sizeof(pliAge),
                           stats.hasLastVideoPliTime,
                           stats.lastVideoPliAgeMs);
    debug_format_event_age(idrRequestAge,
                           sizeof(idrRequestAge),
                           stats.hasLastVideoIdrRequestTime,
                           stats.lastVideoIdrRequestAgeMs);
    debug_format_event_age(idrInputAge,
                           sizeof(idrInputAge),
                           stats.hasLastVideoIdrInputTime,
                           stats.lastVideoIdrInputAgeMs);
    debug_format_keyframe_delay(pliToRequest,
                                sizeof(pliToRequest),
                                stats.hasLastPliToIdrRequestDelay,
                                stats.lastPliToIdrRequestMs);
    debug_format_keyframe_delay(requestToInput,
                                sizeof(requestToInput),
                                stats.hasLastIdrRequestToInputDelay,
                                stats.lastIdrRequestToInputMs);

    debug_command_reply_append(reply,
                               offset,
                               "\n  media summary\n"
                               "    video input     : frames=%llu bytes=%llu\n"
                               "    video window    : valid=%s duration=%llums frames=%llu bytes=%llu "
                               "bitrate=%.2fkbps keyframes=%llu max_frame=%llu max_keyframe=%llu\n"
                               "    video peaks     : bitrate=%.2fkbps max_frame=%llu max_keyframe=%llu\n"
                               "    video broadcast : targets=%llu no_ready=%llu\n"
                               "    video keyframe : pending=%s pli_pending=%s requests=%llu\n"
                               "    video pli      : rx=%llu accepted=%llu deferred=%llu\n"
                               "    video timing   : last_pli=%s last_idr_request=%s last_idr_input=%s\n"
                               "                     pli_to_request=%s request_to_idr_input=%s\n"
                               "    audio input     : frames=%llu bytes=%llu\n"
                               "    audio broadcast : targets=%llu no_ready=%llu\n"
                               "    audio receive   : rtp_packets=%llu payload_bytes=%llu\n",
                               static_cast<unsigned long long>(stats.inputVideoFrames),
                               static_cast<unsigned long long>(stats.inputVideoBytes),
                               debug_bool_text(stats.videoWindowValid),
                               static_cast<unsigned long long>(stats.videoWindowDurationMs),
                               static_cast<unsigned long long>(stats.videoWindowFrames),
                               static_cast<unsigned long long>(stats.videoWindowBytes),
                               static_cast<double>(stats.videoWindowBitrateBps) / 1000.0,
                               static_cast<unsigned long long>(stats.videoWindowKeyFrames),
                               static_cast<unsigned long long>(stats.videoWindowMaxFrameBytes),
                               static_cast<unsigned long long>(stats.videoWindowMaxKeyFrameBytes),
                               static_cast<double>(stats.videoPeakBitrateBps) / 1000.0,
                               static_cast<unsigned long long>(stats.videoMaxFrameBytes),
                               static_cast<unsigned long long>(stats.videoMaxKeyFrameBytes),
                               static_cast<unsigned long long>(stats.videoBroadcastTargets),
                               static_cast<unsigned long long>(stats.videoNoReadySession),
                               debug_bool_text(stats.pendingVideoKeyframeRequest),
                               debug_bool_text(stats.pendingPliKeyframeRequest),
                               static_cast<unsigned long long>(stats.videoKeyframeRequests),
                               static_cast<unsigned long long>(stats.videoPliReceived),
                               static_cast<unsigned long long>(stats.videoPliAccepted),
                               static_cast<unsigned long long>(stats.videoPliDeferred),
                               pliAge,
                               idrRequestAge,
                               idrInputAge,
                               pliToRequest,
                               requestToInput,
                               static_cast<unsigned long long>(stats.inputAudioFrames),
                               static_cast<unsigned long long>(stats.inputAudioBytes),
                               static_cast<unsigned long long>(stats.audioBroadcastTargets),
                               static_cast<unsigned long long>(stats.audioNoReadySession),
                               static_cast<unsigned long long>(stats.incomingAudioPackets),
                               static_cast<unsigned long long>(stats.incomingAudioPayloadBytes));
}

/* 打印每个浏览器 session 的连接状态表格。 */
static void debug_print_session_state_table(char *reply,
                                            size_t *offset,
                                            const std::vector<WebRtcSessionStats> &sessions)
{
    size_t i;

    if (sessions.empty()) {
        debug_command_reply_append(reply, offset, "\n  sessions: none\n");
        return;
    }

    debug_command_reply_append(reply,
                               offset,
                               "\n  session states\n"
                               "    %-24s %-22s %-12s %-12s %-12s %-3s %-3s %-3s %-3s %-4s %-20s\n"
                               "    %-24s %-22s %-12s %-12s %-12s %-3s %-3s %-3s %-3s %-4s %-20s\n",
                               "session_id",
                               "remote",
                               "pc",
                               "ice",
                               "gathering",
                               "sig",
                               "dc",
                               "vid",
                               "aud",
                               "vkey",
                               "path",
                               "------------------------",
                               "----------------------",
                               "------------",
                               "------------",
                               "------------",
                               "---",
                               "---",
                               "---",
                               "---",
                               "----",
                               "--------------------");

    for (i = 0; i < sessions.size(); ++i) {
        debug_command_reply_append(reply,
                                   offset,
                                   "    %-24.24s %-22.22s %-12.12s %-12.12s %-12.12s %-3s %-3s %-3s %-3s %-4s %-20.20s\n",
                                   sessions[i].sessionId.c_str(),
                                   sessions[i].remoteAddress.c_str(),
                                   sessions[i].peerState.c_str(),
                                   sessions[i].iceState.c_str(),
                                   sessions[i].gatheringState.c_str(),
                                   debug_bool_text(sessions[i].signalingReady),
                                   debug_bool_text(sessions[i].dataChannelOpen),
                                   debug_bool_text(sessions[i].videoTrackReady),
                                   debug_bool_text(sessions[i].audioTrackReady),
                                   sessions[i].waitingForVideoKeyframe ? "wait" : "send",
                                   sessions[i].path.c_str());
    }
}

/* 打印每个浏览器 session 的收发计数表格。 */
static void debug_print_session_counter_table(char *reply,
                                              size_t *offset,
                                              const std::vector<WebRtcSessionStats> &sessions)
{
    size_t i;

    if (sessions.empty()) {
        return;
    }

    debug_command_reply_append(reply,
                               offset,
                               "\n  session counters\n"
                                "    %-24s %12s %12s %10s %10s %10s %8s %12s %12s %10s %10s %8s %8s %8s %8s %8s %8s\n"
                                "    %-24s %12s %12s %10s %10s %10s %8s %12s %12s %10s %10s %8s %8s %8s %8s %8s %8s\n",
                                "session_id",
                               "v_frames",
                               "v_bytes",
                               "v_drop",
                               "v_wait",
                               "v_fail",
                               "pli_rx",
                               "a_frames",
                               "a_bytes",
                               "a_drop",
                               "a_fail",
                               "sig_rx",
                               "sig_tx",
                               "cand_l",
                               "cand_r",
                               "dc_rx",
                               "dc_tx",
                                "------------------------",
                               "------------",
                               "------------",
                               "----------",
                               "----------",
                               "----------",
                               "--------",
                               "------------",
                               "------------",
                               "----------",
                               "----------",
                               "--------",
                               "--------",
                               "--------",
                               "--------",
                               "--------",
                               "--------");

    for (i = 0; i < sessions.size(); ++i) {
        debug_command_reply_append(reply,
                                   offset,
                                   "    %-24.24s %12llu %12llu %10llu %10llu %10llu %8llu"
                                   " %12llu %12llu %10llu %10llu"
                                   " %8llu %8llu %8llu %8llu %8llu %8llu\n",
                                   sessions[i].sessionId.c_str(),
                                   static_cast<unsigned long long>(sessions[i].videoFrames),
                                   static_cast<unsigned long long>(sessions[i].videoBytes),
                                   static_cast<unsigned long long>(sessions[i].videoNotReady),
                                   static_cast<unsigned long long>(sessions[i].videoWaitingKeyframeDrops),
                                   static_cast<unsigned long long>(sessions[i].videoSendFail),
                                   static_cast<unsigned long long>(sessions[i].videoPliReceived),
                                   static_cast<unsigned long long>(sessions[i].audioFrames),
                                   static_cast<unsigned long long>(sessions[i].audioBytes),
                                   static_cast<unsigned long long>(sessions[i].audioNotReady),
                                   static_cast<unsigned long long>(sessions[i].audioSendFail),
                                   static_cast<unsigned long long>(sessions[i].signalingRxMessages),
                                   static_cast<unsigned long long>(sessions[i].signalingTxMessages),
                                   static_cast<unsigned long long>(sessions[i].localCandidates),
                                   static_cast<unsigned long long>(sessions[i].remoteCandidates),
                                   static_cast<unsigned long long>(sessions[i].dataChannelRxMessages),
                                   static_cast<unsigned long long>(sessions[i].dataChannelTxMessages));
    }
}

/* 打印每个会话的视频 Track 发送耗时和内部待发送字节高水位。 */
static void debug_print_video_transport_table(
    char *reply,
    size_t *offset,
    const std::vector<WebRtcSessionStats> &sessions)
{
    size_t i;

    if (sessions.empty()) {
        return;
    }

    debug_command_reply_append(reply,
                               offset,
                               "\n  video transport diagnostics\n"
                               "    %-24s %12s %12s %14s %14s %10s\n"
                               "    %-24s %12s %12s %14s %14s %10s\n",
                               "session_id",
                               "send_avg_us",
                               "send_max_us",
                               "buffered_now",
                               "buffered_max",
                               "send_fail",
                               "------------------------",
                               "------------",
                               "------------",
                               "--------------",
                               "--------------",
                               "----------");

    for (i = 0; i < sessions.size(); ++i) {
        debug_command_reply_append(
            reply,
            offset,
            "    %-24.24s %12llu %12llu %14llu %14llu %10llu\n",
            sessions[i].sessionId.c_str(),
            static_cast<unsigned long long>(sessions[i].videoSendCallAverageUs),
            static_cast<unsigned long long>(sessions[i].videoSendCallMaxUs),
            static_cast<unsigned long long>(sessions[i].videoBufferedAmount),
            static_cast<unsigned long long>(sessions[i].videoBufferedAmountMax),
            static_cast<unsigned long long>(sessions[i].videoSendFail));
    }
}

/**
 * @brief 打印编码视频帧到 H.264 RTP 分片的会话级累计统计。
 * @param[in,out] reply shell 回复缓冲区。
 * @param[in,out] offset 当前写入偏移。
 * @param[in] sessions 当前输出端点的会话统计快照。
 *
 * 这里的 packets/bytes 表示 packetizer 已生成的数据，不代表 ICE/UDP 已成功发送。
 * 设备抓包可通过 latest/largest 行中的 rtp_ts 与 RTP timestamp 逐帧交叉核对。
 */
static void debug_print_video_rtp_frame_table(
    char *reply,
    size_t *offset,
    const std::vector<WebRtcSessionStats> &sessions)
{
    const WebRtcRtpFrameDiagnosticsStats *rtpStats;
    size_t i;

    if (sessions.empty()) {
        return;
    }

    debug_command_reply_append(
        reply,
        offset,
        "\n  video RTP frame diagnostics (packetizer generated, not network delivered)\n"
        "    %-24s %10s %12s %12s %8s %8s %8s %8s %8s %8s\n"
        "    %-24s %10s %12s %12s %8s %8s %8s %8s %8s %8s\n",
        "session_id",
        "frames",
        "rtp_packets",
        "rtp_bytes",
        "no_rtp",
        "bad_rtp",
        "seq_disc",
        "ts_diff",
        "overlap",
        "orphan",
        "------------------------",
        "----------",
        "------------",
        "------------",
        "--------",
        "--------",
        "--------",
        "--------",
        "--------",
        "--------");

    for (i = 0; i < sessions.size(); ++i) {
        rtpStats = &sessions[i].videoRtp;
        debug_command_reply_append(
            reply,
            offset,
            "    %-24.24s %10llu %12llu %12llu %8llu %8llu %8llu %8llu %8llu %8llu\n",
            sessions[i].sessionId.c_str(),
            static_cast<unsigned long long>(rtpStats->frames),
            static_cast<unsigned long long>(rtpStats->generatedPackets),
            static_cast<unsigned long long>(rtpStats->generatedBytes),
            static_cast<unsigned long long>(rtpStats->framesWithoutRtp),
            static_cast<unsigned long long>(rtpStats->parseFailures),
            static_cast<unsigned long long>(rtpStats->sequenceDiscontinuities),
            static_cast<unsigned long long>(rtpStats->timestampMismatches),
            static_cast<unsigned long long>(rtpStats->overlappingFrames),
            static_cast<unsigned long long>(rtpStats->orphanBatches));
    }

    debug_command_reply_append(
        reply,
        offset,
        "\n  latest/largest generated RTP frame\n"
        "    %-24s %-7s %10s %5s %10s %10s %8s %8s %8s %8s %8s %10s\n"
        "    %-24s %-7s %10s %5s %10s %10s %8s %8s %8s %8s %8s %10s\n",
        "session_id",
        "sample",
        "frame_id",
        "key",
        "encoded",
        "rtp_ts",
        "packets",
        "rtp_bytes",
        "seq_first",
        "seq_last",
        "marker",
        "buffered",
        "------------------------",
        "-------",
        "----------",
        "-----",
        "----------",
        "----------",
        "--------",
        "--------",
        "--------",
        "--------",
        "--------",
        "----------");

    for (i = 0; i < sessions.size(); ++i) {
        rtpStats = &sessions[i].videoRtp;
        if (rtpStats->latestFrame.valid) {
            debug_command_reply_append(
                reply,
                offset,
                "    %-24.24s %-7s %10llu %5s %10llu %10u %8llu %8llu %8u %8u %8s %10llu\n",
                sessions[i].sessionId.c_str(),
                "latest",
                static_cast<unsigned long long>(rtpStats->latestFrame.frameId),
                rtpStats->latestFrame.keyFrame ? "yes" : "no",
                static_cast<unsigned long long>(rtpStats->latestFrame.encodedBytes),
                static_cast<unsigned int>(rtpStats->latestFrame.rtpTimestamp),
                static_cast<unsigned long long>(rtpStats->latestFrame.rtpPackets),
                static_cast<unsigned long long>(rtpStats->latestFrame.rtpBytes),
                static_cast<unsigned int>(rtpStats->latestFrame.firstSequence),
                static_cast<unsigned int>(rtpStats->latestFrame.lastSequence),
                rtpStats->latestFrame.markerSeen ? "yes" : "no",
                static_cast<unsigned long long>(rtpStats->latestFrame.bufferedAmount));
        }
        if (rtpStats->largestFrame.valid) {
            debug_command_reply_append(
                reply,
                offset,
                "    %-24.24s %-7s %10llu %5s %10llu %10u %8llu %8llu %8u %8u %8s %10llu\n",
                sessions[i].sessionId.c_str(),
                "largest",
                static_cast<unsigned long long>(rtpStats->largestFrame.frameId),
                rtpStats->largestFrame.keyFrame ? "yes" : "no",
                static_cast<unsigned long long>(rtpStats->largestFrame.encodedBytes),
                static_cast<unsigned int>(rtpStats->largestFrame.rtpTimestamp),
                static_cast<unsigned long long>(rtpStats->largestFrame.rtpPackets),
                static_cast<unsigned long long>(rtpStats->largestFrame.rtpBytes),
                static_cast<unsigned int>(rtpStats->largestFrame.firstSequence),
                static_cast<unsigned int>(rtpStats->largestFrame.lastSequence),
                rtpStats->largestFrame.markerSeen ? "yes" : "no",
                static_cast<unsigned long long>(rtpStats->largestFrame.bufferedAmount));
        }
    }
}

/* 打印浏览器到设备的音频 RTP 接收质量和最近包位置。 */
static void debug_print_incoming_audio_table(
    char *reply,
    size_t *offset,
    const std::vector<WebRtcSessionStats> &sessions)
{
    size_t i = 0;

    if (sessions.empty()) {
        return;
    }

    debug_command_reply_append(reply,
                               offset,
                               "\n  incoming audio RTP\n"
                               "    %-24s %10s %10s %8s %8s %8s %8s %8s %8s %8s %10s %8s %10s\n"
                               "    %-24s %10s %10s %8s %8s %8s %8s %8s %8s %8s %10s %8s %10s\n",
                               "session_id", "packets", "payload", "bad", "bad_pt", "rtcp",
                               "gaps", "dup", "reorder", "ssrc_chg", "last_ssrc",
                               "last_seq", "last_ts",
                               "------------------------", "----------", "----------", "--------", "--------",
                               "--------", "--------", "--------", "--------", "--------",
                               "----------", "--------", "----------");

    for (i = 0; i < sessions.size(); ++i) {
        debug_command_reply_append(
            reply,
            offset,
            "    %-24.24s %10llu %10llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %10u %8u %10u\n",
            sessions[i].sessionId.c_str(),
            static_cast<unsigned long long>(sessions[i].incomingAudioPackets),
            static_cast<unsigned long long>(sessions[i].incomingAudioPayloadBytes),
            static_cast<unsigned long long>(sessions[i].incomingAudioMalformed),
            static_cast<unsigned long long>(sessions[i].incomingAudioPtMismatch),
            static_cast<unsigned long long>(sessions[i].incomingAudioRtcpPackets),
            static_cast<unsigned long long>(sessions[i].incomingAudioSequenceGaps),
            static_cast<unsigned long long>(sessions[i].incomingAudioDuplicates),
            static_cast<unsigned long long>(sessions[i].incomingAudioOutOfOrder),
            static_cast<unsigned long long>(sessions[i].incomingAudioSsrcChanges),
            static_cast<unsigned int>(sessions[i].incomingAudioLastSsrc),
            static_cast<unsigned int>(sessions[i].incomingAudioLastSequence),
            static_cast<unsigned int>(sessions[i].incomingAudioLastTimestamp));
    }
}

/* 打印 PLI 测试的 session 级状态，便于确认 IDR 是否已抑制、是否由 PLI 或超时恢复。 */
static void debug_print_pli_test_table(char *reply,
                                       size_t *offset,
                                       const std::vector<WebRtcSessionStats> &sessions)
{
    size_t i;
    bool hasTestRecord;

    hasTestRecord = false;
    for (i = 0; i < sessions.size(); ++i) {
        if (sessions[i].pliTestSuppressingVideo || sessions[i].pliTestStarts > 0) {
            hasTestRecord = true;
            break;
        }
    }
    if (!hasTestRecord) {
        return;
    }

    debug_command_reply_append(reply,
                               offset,
                               "\n  PLI test\n"
                                "    %-24s %-12s %12s %16s %14s %12s\n"
                                "    %-24s %-12s %12s %16s %14s %12s\n",
                                "session_id",
                               "state",
                               "starts",
                               "video_suppressed",
                               "pli_recovered",
                               "timeouts",
                                "------------------------",
                               "------------",
                               "------------",
                               "----------------",
                               "--------------",
                               "------------");
    for (i = 0; i < sessions.size(); ++i) {
        if (!sessions[i].pliTestSuppressingVideo && sessions[i].pliTestStarts == 0) {
            continue;
        }
        debug_command_reply_append(reply,
                                   offset,
                                    "    %-24.24s %-12s %12llu %16llu %14llu %12llu\n",
                                    sessions[i].sessionId.c_str(),
                                   sessions[i].pliTestSuppressingVideo ? "WAIT_PLI" : "IDLE",
                                   static_cast<unsigned long long>(sessions[i].pliTestStarts),
                                   static_cast<unsigned long long>(sessions[i].pliTestSuppressedVideoFrames),
                                   static_cast<unsigned long long>(sessions[i].pliTestPliRecovered),
                                   static_cast<unsigned long long>(sessions[i].pliTestTimeouts));
    }
}

/*
 * getWebRTC shell 命令处理函数。
 * 调用时机：用户执行 ipcamctl getWebRTC 时由 debugCommandServer 调用，函数只读取快照并格式化文本。
 */
static int debug_handle_get_webrtc(void *user_data, const char *input, char *output)
{
    WebRtcStreamEndpointStats stats;
    std::unique_lock<std::mutex> lock(g_web_rtc_debug_mutex, std::defer_lock);
    size_t offset;
    size_t i;

    (void)user_data;
    (void)input;

    offset = 0;
    lock.lock();

    debug_command_reply_append(output,
                               &offset,
                               "WebRTC Debug\n"
                               "============\n"
                               "output_count : %zu\n",
                               g_web_rtc_debug_outputs.size());

    if (g_web_rtc_debug_outputs.empty()) {
        debug_command_reply_append(output, &offset, "\nno WebRTC output registered\n");
        return MEDIA_OK;
    }

    /*
     * 查询期间持有调试模块全局锁，保证 stop/unregister 不会释放端点或信令适配器。
     * getStats() 只读取快照，不回调 webRTCDebug，因此不会形成反向锁依赖。
     */
    for (i = 0; i < g_web_rtc_debug_outputs.size(); ++i) {
        if (!g_web_rtc_debug_outputs[i].endpoint) {
            continue;
        }

        stats = WebRtcStreamEndpointStats();
        g_web_rtc_debug_outputs[i].endpoint->getStats(stats);
        debug_command_reply_append(output, &offset, "\n");
        debug_print_output_overview(output, &offset, i, stats);
        debug_print_media_summary(output, &offset, stats);
        debug_print_session_state_table(output, &offset, stats.sessions);
        debug_print_session_counter_table(output, &offset, stats.sessions);
        debug_print_video_transport_table(output, &offset, stats.sessions);
        debug_print_video_rtp_frame_table(output, &offset, stats.sessions);
        debug_print_incoming_audio_table(output, &offset, stats.sessions);
        debug_print_pli_test_table(output, &offset, stats.sessions);
    }

    return MEDIA_OK;
}

/*
 * testWebRTCPLI <output_id> <session_id> <on|off>
 * on 会持续抑制指定 session 的全部视频帧，直到收到该 session 的 PLI/FIR 或 15 秒超时。
 */
static int debug_handle_test_webrtc_pli(void *user_data, const char *input, char *output)
{
    WebRtcStreamEndpoint *endpoint;
    std::unique_lock<std::mutex> lock(g_web_rtc_debug_mutex, std::defer_lock);
    char action[8] = {0};
    char sessionId[129] = {0};
    size_t offset;
    long outputIndex;
    int enabled;
    int parseCount;

    (void)user_data;
    offset = 0;
    endpoint = NULL;
    outputIndex = -1;
    enabled = 0;
    parseCount = 0;
    output[0] = '\0';
    debug_command_reply_append(output, &offset, "cmd=testWebRTCPLI\n");

    if (!input) {
        debug_command_reply_append(output,
                                   &offset,
                                   "ret=-1\nusage=testWebRTCPLI <output_id> <session_id> <on|off>\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    parseCount = sscanf(input, "%ld %128s %7s", &outputIndex, sessionId, action);
    if (parseCount != 3 || outputIndex < 0 || sessionId[0] == '\0' ||
        (strcmp(action, "on") != 0 && strcmp(action, "off") != 0)) {
        debug_command_reply_append(output,
                                   &offset,
                                   "ret=-1\nusage=testWebRTCPLI <output_id> <session_id> <on|off>\n");
        return MEDIA_ERR_INVALID_PARAM;
    }
    enabled = strcmp(action, "on") == 0;

    lock.lock();
    if (static_cast<size_t>(outputIndex) >= g_web_rtc_debug_outputs.size() ||
        !g_web_rtc_debug_outputs[outputIndex].endpoint) {
        debug_command_reply_append(output,
                                   &offset,
                                   "ret=-1\nerror=output_id %ld not found\n",
                                   outputIndex);
        return MEDIA_ERR_INVALID_PARAM;
    }
    endpoint = g_web_rtc_debug_outputs[outputIndex].endpoint;
    if (!endpoint->setSessionPliTestVideoSuppression(sessionId, enabled)) {
        debug_command_reply_append(output,
                                   &offset,
                                   "ret=-1\nerror=session %s is unavailable or video track is not ready\n",
                                   sessionId);
        return MEDIA_ERR_NOT_READY;
    }

    debug_command_reply_append(output,
                               &offset,
                               "ret=0\noutput_id=%ld\nsession_id=%s\nstate=%s\n",
                               outputIndex,
                               sessionId,
                               enabled ? "WAIT_PLI" : "IDLE");
    return MEDIA_OK;
}

/* 按需注册 getWebRTC 命令，避免多个 WebRTC 输出通道重复注册同名命令。 */
static int debug_ensure_command_registered()
{
    int ret;

    if (!g_web_rtc_status_command_registered) {
        ret = regDebugCmd("getWebRTC", debug_handle_get_webrtc, NULL);
        if (ret != MEDIA_OK) {
            LOG_WARN("[WEBRTC] register shell command getWebRTC failed ret=%d", ret);
            return ret;
        }
        g_web_rtc_status_command_registered = true;
    }

    if (!g_web_rtc_pli_test_command_registered) {
        ret = regDebugCmd("testWebRTCPLI", debug_handle_test_webrtc_pli, NULL);
        if (ret != MEDIA_OK) {
            LOG_WARN("[WEBRTC] register shell command testWebRTCPLI failed ret=%d", ret);
            return ret;
        }
        g_web_rtc_pli_test_command_registered = true;
    }
    return MEDIA_OK;
}

/*
 * 注册 WebRTC 输出的媒体端点。
 * 同一个端点重复注册会被忽略；端点快照已经包含共享信令连接状态。
 */
int web_rtc_debug_register_output(WebRtcStreamEndpoint *endpoint)
{
    std::vector<WebRtcDebugOutput>::iterator iter;
    std::unique_lock<std::mutex> lock(g_web_rtc_debug_mutex, std::defer_lock);
    WebRtcDebugOutput output = {};
    int ret;

    if (!endpoint) {
        LOG_ERROR("[WEBRTC] debug register failed: endpoint is null");
        return MEDIA_ERR_INVALID_PARAM;
    }

    lock.lock();

    iter = std::find_if(g_web_rtc_debug_outputs.begin(),
                        g_web_rtc_debug_outputs.end(),
                        [endpoint](const WebRtcDebugOutput &output) {
                            return output.endpoint == endpoint;
                        });
    if (iter == g_web_rtc_debug_outputs.end()) {
        output.endpoint = endpoint;
        g_web_rtc_debug_outputs.push_back(output);
    }

    ret = debug_ensure_command_registered();
    if (ret != MEDIA_OK) {
        return ret;
    }

    return MEDIA_OK;
}

/*
 * 从调试命令模块注销 WebRTC 输出。
 * 调用时机：释放信令适配器或媒体端点前，保证 shell 查询不会访问悬空指针。
 */
void web_rtc_debug_unregister_output(WebRtcStreamEndpoint *endpoint)
{
    std::vector<WebRtcDebugOutput>::iterator iter;
    std::unique_lock<std::mutex> lock(g_web_rtc_debug_mutex, std::defer_lock);

    if (!endpoint) {
        return;
    }

    lock.lock();

    iter = std::remove_if(g_web_rtc_debug_outputs.begin(),
                          g_web_rtc_debug_outputs.end(),
                          [endpoint](const WebRtcDebugOutput &output) {
                              return output.endpoint == endpoint;
                          });
    g_web_rtc_debug_outputs.erase(iter, g_web_rtc_debug_outputs.end());
}

} // namespace webrtc
} // namespace rkmedia
