(function () {
    "use strict";

    const BROWSER_TEST_PAGE_VERSION = "2026-10-30-video-diagnostics-1";
    const VIDEO_STATS_INTERVAL_MS = 500;
    const VIDEO_STATS_LOG_MAX_LINES = 240;
    // 两个页面入口都从当前脚本所在目录加载关键帧 worker。
    const KEYFRAME_WORKER_URL = new URL("keyframe-worker.js", document.currentScript.src);

    const els = {
        wsUrl: document.getElementById("wsUrl"),
        cloudDeviceId: document.getElementById("cloudDeviceId"),
        cloudStreamId: document.getElementById("cloudStreamId"),
        cloudToken: document.getElementById("cloudToken"),
        stunHost: document.getElementById("stunHost"),
        stunPort: document.getElementById("stunPort"),
        turnHost: document.getElementById("turnHost"),
        turnPort: document.getElementById("turnPort"),
        turnUser: document.getElementById("turnUser"),
        turnPassword: document.getElementById("turnPassword"),
        relayOnly: document.getElementById("relayOnly"),
        wsConnectBtn: document.getElementById("wsConnectBtn"),
        wsCloseBtn: document.getElementById("wsCloseBtn"),
        receiveVideo: document.getElementById("receiveVideo"),
        sendMicrophone: document.getElementById("sendMicrophone"),
        browserAudio3A: document.getElementById("browserAudio3A"),
        startBtn: document.getElementById("startBtn"),
        pingBtn: document.getElementById("pingBtn"),
        statusBtn: document.getElementById("statusBtn"),
        resetBtn: document.getElementById("resetBtn"),
        ipcInput: document.getElementById("ipcInput"),
        sendIpcBtn: document.getElementById("sendIpcBtn"),
        clearIpcBtn: document.getElementById("clearIpcBtn"),
        clearLogBtn: document.getElementById("clearLogBtn"),
        wsState: document.getElementById("wsState"),
        pcState: document.getElementById("pcState"),
        iceState: document.getElementById("iceState"),
        icePath: document.getElementById("icePath"),
        gatheringState: document.getElementById("gatheringState"),
        dcState: document.getElementById("dcState"),
        localSdpType: document.getElementById("localSdpType"),
        remoteSdpType: document.getElementById("remoteSdpType"),
        localSdp: document.getElementById("localSdp"),
        remoteSdp: document.getElementById("remoteSdp"),
        eventLog: document.getElementById("eventLog"),
        ipcLog: document.getElementById("ipcLog"),
        remoteVideo: document.getElementById("remoteVideo"),
        videoHint: document.getElementById("videoHint"),
        requestKeyFrameBtn: document.getElementById("requestKeyFrameBtn"),
        keyFrameRequestState: document.getElementById("keyFrameRequestState"),
        keyFrameArrivalLatency: document.getElementById("keyFrameArrivalLatency"),
        keyFrameRenderLatency: document.getElementById("keyFrameRenderLatency"),
        whiteboardRemoveBtn: document.getElementById("whiteboardRemoveBtn"),
        whiteboardReturnBtn: document.getElementById("whiteboardReturnBtn"),
        exportStatsBtn: document.getElementById("exportStatsBtn"),
        clearStatsBtn: document.getElementById("clearStatsBtn"),
        statsBitrate: document.getElementById("statsBitrate"),
        statsPackets: document.getElementById("statsPackets"),
        statsFrames: document.getElementById("statsFrames"),
        statsFreeze: document.getElementById("statsFreeze"),
        statsJitter: document.getElementById("statsJitter"),
        statsRtt: document.getElementById("statsRtt"),
        statsKeyFrames: document.getElementById("statsKeyFrames"),
        statsIcePath: document.getElementById("statsIcePath"),
        statsLog: document.getElementById("statsLog"),
    };

    let ws = null;
    let pc = null;
    let dc = null;
    let pendingLocalCandidates = [];
    let cloudOfferSent = false;
    let pendingRemoteCandidates = [];
    let cloudAuthenticated = false;
    let cloudSessionId = "";
    let cloudRequestId = "";
    let localAudioStream = null;
    let keyFrameWorker = null;
    let keyFramePort = null;
    let videoReceiver = null;
    let renderedFrameCallbackId = 0;
    let keyFrameRequestSequence = 0;
    let pendingKeyFrameRequest = null;
    let keyFrameRequestTimeoutId = 0;
    let videoStatsTimerId = 0;
    let previousVideoStatsSample = null;
    let latestVideoStatsRow = null;
    let videoStatsSequence = 0;
    let diagnosticLogLines = [];
    let diagnosticRows = [];
    const renderedVideoFrames = new Map();

    function now() {
        return new Date().toLocaleTimeString("zh-CN", { hour12: false });
    }

    function log(message) {
        els.eventLog.textContent += `[${now()}] ${message}\n`;
        els.eventLog.scrollTop = els.eventLog.scrollHeight;
    }

    function logIpc(direction, message) {
        els.ipcLog.textContent += `[${now()}] ${direction} ${message}\n`;
        els.ipcLog.scrollTop = els.ipcLog.scrollHeight;
    }

    /* 将专项诊断文本写入独立窗口，并限制页面保留行数以避免长时间测试占用过多内存。 */
    function logVideoDiagnostic(message) {
        diagnosticLogLines.push(`[${now()}] ${message}`);
        if (diagnosticLogLines.length > VIDEO_STATS_LOG_MAX_LINES) {
            diagnosticLogLines.splice(0,
                diagnosticLogLines.length - VIDEO_STATS_LOG_MAX_LINES);
        }
        els.statsLog.textContent = `${diagnosticLogLines.join("\n")}\n`;
        els.statsLog.scrollTop = els.statsLog.scrollHeight;
    }

    /* 把可能为空或非数字的 WebRTC 统计字段转换为稳定数值。 */
    function statsNumber(value) {
        const number = Number(value);

        return Number.isFinite(number) ? number : 0;
    }

    /* 格式化可读码率，CSV仍保留原始 bit/s 数值。 */
    function formatBitrate(bitsPerSecond) {
        if (bitsPerSecond >= 1000000) {
            return `${(bitsPerSecond / 1000000).toFixed(2)} Mbps`;
        }
        return `${(bitsPerSecond / 1000).toFixed(2)} kbps`;
    }

    /* 清空当前PeerConnection对应的采样基线、CSV数据和页面统计。 */
    function resetVideoDiagnostics() {
        previousVideoStatsSample = null;
        latestVideoStatsRow = null;
        videoStatsSequence = 0;
        diagnosticLogLines = [];
        diagnosticRows = [];
        els.statsLog.textContent = "";
        els.statsBitrate.textContent = "-";
        els.statsPackets.textContent = "-";
        els.statsFrames.textContent = "-";
        els.statsFreeze.textContent = "-";
        els.statsJitter.textContent = "-";
        els.statsRtt.textContent = "-";
        els.statsKeyFrames.textContent = "-";
        els.statsIcePath.textContent = "-";
        updateButtons();
    }

    /* 停止周期采样；关闭PeerConnection时必须调用，避免旧定时器读取新会话。 */
    function stopVideoStatsSampling() {
        if (videoStatsTimerId) {
            window.clearInterval(videoStatsTimerId);
            videoStatsTimerId = 0;
        }
    }

    /* 从统计报告中寻找浏览器最终使用的候选对及两端候选。 */
    function findSelectedCandidatePair(reports) {
        const transport = [...reports.values()].find((item) =>
            item.type === "transport" && item.selectedCandidatePairId);
        const pair = transport ? reports.get(transport.selectedCandidatePairId) :
            [...reports.values()].find((item) => item.type === "candidate-pair" &&
                item.nominated && item.state === "succeeded");
        const local = pair ? reports.get(pair.localCandidateId) : null;
        const remote = pair ? reports.get(pair.remoteCandidateId) : null;

        return { pair, local, remote };
    }

    /**
     * 采集一次浏览器接收端统计。
     * 码率和帧率通过相邻两次累计值求差得到，累计丢包、freeze和关键帧保留原值，
     * 从而同时观察瞬时变化和会话整体结果。
     */
    async function collectVideoStats(peer) {
        let reports;
        let inbound;
        let candidateInfo;
        let current;
        let previous;
        let intervalMs;
        let bitrateBps;
        let receivedFps;
        let decodedFps;
        let icePath;
        let row;

        try {
            reports = await peer.getStats();
        } catch (error) {
            if (pc === peer) {
                logVideoDiagnostic(`读取 getStats() 失败：${error.message}`);
            }
            return;
        }
        if (pc !== peer) {
            return;
        }

        inbound = [...reports.values()].find((item) =>
            item.type === "inbound-rtp" && !item.isRemote &&
            (item.kind === "video" || item.mediaType === "video"));
        if (!inbound) {
            return;
        }

        candidateInfo = findSelectedCandidatePair(reports);
        current = {
            sampledAtMs: Date.now(),
            bytesReceived: statsNumber(inbound.bytesReceived),
            packetsReceived: statsNumber(inbound.packetsReceived),
            packetsLost: statsNumber(inbound.packetsLost),
            framesReceived: statsNumber(inbound.framesReceived),
            framesDecoded: statsNumber(inbound.framesDecoded),
        };
        previous = previousVideoStatsSample;
        intervalMs = previous ? current.sampledAtMs - previous.sampledAtMs : 0;
        bitrateBps = previous && intervalMs > 0
            ? Math.max(0, current.bytesReceived - previous.bytesReceived) * 8 * 1000 / intervalMs
            : 0;
        receivedFps = previous && intervalMs > 0
            ? Math.max(0, current.framesReceived - previous.framesReceived) * 1000 / intervalMs
            : 0;
        decodedFps = previous && intervalMs > 0
            ? Math.max(0, current.framesDecoded - previous.framesDecoded) * 1000 / intervalMs
            : 0;
        icePath = candidateInfo.local && candidateInfo.remote
            ? `${candidateInfo.local.candidateType}→${candidateInfo.remote.candidateType}`
            : "-";

        ++videoStatsSequence;
        row = {
            type: "sample",
            sequence: videoStatsSequence,
            timestamp: new Date(current.sampledAtMs).toISOString(),
            elapsedMs: intervalMs,
            bitrateBps: Math.round(bitrateBps),
            bytesReceived: current.bytesReceived,
            packetsReceived: current.packetsReceived,
            packetsLost: current.packetsLost,
            jitterMs: statsNumber(inbound.jitter) * 1000,
            framesReceived: current.framesReceived,
            framesDecoded: current.framesDecoded,
            framesDropped: statsNumber(inbound.framesDropped),
            receivedFps,
            decodedFps,
            freezeCount: statsNumber(inbound.freezeCount),
            freezeDurationMs: statsNumber(inbound.totalFreezesDuration || inbound.freezeDuration) * 1000,
            keyFramesDecoded: statsNumber(inbound.keyFramesDecoded),
            currentRttMs: candidateInfo.pair
                ? statsNumber(candidateInfo.pair.currentRoundTripTime) * 1000
                : 0,
            icePath,
            marker: "",
        };

        diagnosticRows.push(row);
        latestVideoStatsRow = row;
        previousVideoStatsSample = current;
        els.statsBitrate.textContent = formatBitrate(row.bitrateBps);
        els.statsPackets.textContent = `${row.packetsReceived} / ${row.packetsLost}`;
        els.statsFrames.textContent = `${row.receivedFps.toFixed(1)} / ${row.decodedFps.toFixed(1)} FPS`;
        els.statsFreeze.textContent = `${row.freezeCount} / ${row.freezeDurationMs.toFixed(0)} ms`;
        els.statsJitter.textContent = `${row.jitterMs.toFixed(2)} ms`;
        els.statsRtt.textContent = candidateInfo.pair &&
            Number.isFinite(Number(candidateInfo.pair.currentRoundTripTime))
            ? `${row.currentRttMs.toFixed(2)} ms`
            : "-";
        els.statsKeyFrames.textContent = String(row.keyFramesDecoded);
        els.statsIcePath.textContent = row.icePath;
        logVideoDiagnostic(`sample=${row.sequence} bitrate=${formatBitrate(row.bitrateBps)} ` +
            `packets=${row.packetsReceived}/${row.packetsLost} ` +
            `fps=${row.receivedFps.toFixed(1)}/${row.decodedFps.toFixed(1)} ` +
            `freeze=${row.freezeCount}/${row.freezeDurationMs.toFixed(0)}ms ` +
            `ice=${row.icePath}`);
        updateButtons();
    }

    /* 为新PeerConnection启动独立的500 ms统计采样。 */
    function startVideoStatsSampling(peer) {
        stopVideoStatsSampling();
        resetVideoDiagnostics();
        videoStatsTimerId = window.setInterval(() => {
            collectVideoStats(peer);
        }, VIDEO_STATS_INTERVAL_MS);
    }

    /* 在CSV时间轴中插入人工动作事件，并复制最近一次统计便于前后对比。 */
    function recordWhiteboardMarker(marker) {
        const base = latestVideoStatsRow || {};
        const row = { ...base };

        ++videoStatsSequence;
        row.type = "marker";
        row.sequence = videoStatsSequence;
        row.timestamp = new Date().toISOString();
        row.marker = marker;
        diagnosticRows.push(row);
        logVideoDiagnostic(`MARKER ${marker}`);
        log(`白板动作标记：${marker}`);
        updateButtons();
    }

    /* 将诊断行导出为CSV，便于与设备日志按时间戳对齐。 */
    function exportVideoStatsCsv() {
        const columns = ["type", "sequence", "timestamp", "elapsedMs", "bitrateBps",
            "bytesReceived", "packetsReceived", "packetsLost", "jitterMs",
            "framesReceived", "framesDecoded", "framesDropped", "receivedFps",
            "decodedFps", "freezeCount", "freezeDurationMs", "keyFramesDecoded",
            "currentRttMs", "icePath", "marker"];
        const escapeCsv = (value) => `"${String(value === undefined ? "" : value)
            .replace(/"/g, "\"\"")}"`;
        const lines = [columns.join(",")];
        let csv;
        let blob;
        let url;
        let link;

        diagnosticRows.forEach((row) => {
            lines.push(columns.map((column) => escapeCsv(row[column])).join(","));
        });
        csv = `\uFEFF${lines.join("\r\n")}\r\n`;
        blob = new Blob([csv], { type: "text/csv;charset=utf-8" });
        url = URL.createObjectURL(blob);
        link = document.createElement("a");
        link.href = url;
        link.download = `webrtc-video-diagnostics-${Date.now()}.csv`;
        document.body.appendChild(link);
        link.click();
        link.remove();
        URL.revokeObjectURL(url);
        log(`已导出白板专项统计：${diagnosticRows.length} 行`);
    }

    /*
     * 只向浏览器提交其声明支持的3A约束。开关关闭时同样显式传入false，
     * 避免audio:true继续沿用浏览器默认处理策略。
     */
    function buildMicrophoneAudioConstraints(enableBrowserAudio3A) {
        const supportedConstraints = navigator.mediaDevices.getSupportedConstraints();
        const audioConstraints = {};
        const processingConstraints = ["echoCancellation", "noiseSuppression", "autoGainControl"];

        processingConstraints.forEach((constraintName) => {
            if (supportedConstraints[constraintName]) {
                audioConstraints[constraintName] = enableBrowserAudio3A;
            }
        });
        return audioConstraints;
    }

    /* 打印浏览器最终采用的麦克风参数；未报告的字段不能视为已经启用。 */
    function logMicrophoneSettings(track, requestedAudio3A) {
        const settings = track.getSettings();
        const readSetting = (name) => Object.prototype.hasOwnProperty.call(settings, name)
            ? String(settings[name])
            : "未报告";

        log(`浏览器3A请求：${requestedAudio3A ? "开启" : "关闭"}`);
        log(`麦克风实际设置：AEC=${readSetting("echoCancellation")} NS=${readSetting("noiseSuppression")} AGC=${readSetting("autoGainControl")} rate=${readSetting("sampleRate")}Hz channels=${readSetting("channelCount")}`);
    }

    function setText(el, text, stateClass) {
        el.textContent = text;
        el.classList.remove("state-ok", "state-bad");
        if (stateClass) {
            el.classList.add(stateClass);
        }
    }

    function updateButtons() {
        const wsOpen = ws && ws.readyState === WebSocket.OPEN;
        const dcOpen = dc && dc.readyState === "open";
        const keyFrameReady = keyFramePort && videoReceiver && videoReceiver.track.readyState === "live";

        els.wsConnectBtn.disabled = wsOpen;
        els.wsCloseBtn.disabled = !ws;
        els.startBtn.textContent = "打开云端会话";
        els.startBtn.disabled = !wsOpen || !cloudAuthenticated ||
            !!cloudRequestId || !!cloudSessionId;
        els.pingBtn.disabled = !dcOpen;
        els.statusBtn.disabled = !dcOpen;
        els.ipcInput.disabled = !dcOpen;
        els.sendIpcBtn.disabled = !dcOpen;
        els.requestKeyFrameBtn.disabled = !keyFrameReady || !!pendingKeyFrameRequest;
        els.whiteboardRemoveBtn.disabled = !pc || !latestVideoStatsRow;
        els.whiteboardReturnBtn.disabled = !pc || !latestVideoStatsRow;
        els.exportStatsBtn.disabled = diagnosticRows.length === 0;
    }

    /* 判断当前浏览器是否支持接收端 WebRTC Encoded Transform。 */
    function supportsKeyFrameRequest() {
        return typeof Worker === "function" &&
            typeof MessageChannel === "function" &&
            typeof RTCRtpScriptTransform === "function";
    }

    /* 停止关键帧测试相关资源，并恢复页面初始状态。 */
    function closeKeyFrameTest() {
        if (keyFrameRequestTimeoutId) {
            window.clearTimeout(keyFrameRequestTimeoutId);
            keyFrameRequestTimeoutId = 0;
        }
        if (renderedFrameCallbackId && typeof els.remoteVideo.cancelVideoFrameCallback === "function") {
            els.remoteVideo.cancelVideoFrameCallback(renderedFrameCallbackId);
            renderedFrameCallbackId = 0;
        }
        if (keyFramePort) {
            keyFramePort.close();
            keyFramePort = null;
        }
        if (keyFrameWorker) {
            keyFrameWorker.terminate();
            keyFrameWorker = null;
        }

        videoReceiver = null;
        pendingKeyFrameRequest = null;
        renderedVideoFrames.clear();
        els.keyFrameArrivalLatency.textContent = "-";
        els.keyFrameRenderLatency.textContent = "-";
        setText(els.keyFrameRequestState,
            supportsKeyFrameRequest() ? "等待视频" : "浏览器不支持",
            supportsKeyFrameRequest() ? "" : "state-bad");
        updateButtons();
    }

    /* 使用关键帧 RTP 时间戳完成出图统计，确保统计对象确实是请求返回的关键帧。 */
    function completeKeyFrameRender(request, renderedAt) {
        let renderLatency;

        if (!pendingKeyFrameRequest || pendingKeyFrameRequest.id !== request.id) {
            return;
        }

        renderLatency = renderedAt - request.requestedAt;
        els.keyFrameRenderLatency.textContent = `${renderLatency} ms`;
        setText(els.keyFrameRequestState, "画面已恢复", "state-ok");
        log(`关键帧恢复完成：到达=${request.arrivalLatency}ms，出图=${renderLatency}ms`);
        window.clearTimeout(keyFrameRequestTimeoutId);
        keyFrameRequestTimeoutId = 0;
        pendingKeyFrameRequest = null;
        updateButtons();
    }

    /* 持续记录 video 元素真正呈现的 WebRTC RTP 时间戳。 */
    function startRenderedFrameMonitor() {
        let monitor;

        if (typeof els.remoteVideo.requestVideoFrameCallback !== "function") {
            return;
        }

        monitor = () => {
            renderedFrameCallbackId = els.remoteVideo.requestVideoFrameCallback((unusedNow, metadata) => {
                const request = pendingKeyFrameRequest;
                const rtpTimestamp = metadata.rtpTimestamp;
                const renderedAt = Date.now();
                let oldestTimestamp;

                if (rtpTimestamp !== undefined) {
                    renderedVideoFrames.set(rtpTimestamp, renderedAt);
                    if (renderedVideoFrames.size > 30) {
                        oldestTimestamp = renderedVideoFrames.keys().next().value;
                        renderedVideoFrames.delete(oldestTimestamp);
                    }
                }
                if (request && request.keyFrameReceived &&
                    (request.rtpTimestamp === undefined || request.rtpTimestamp === rtpTimestamp)) {
                    completeKeyFrameRender(request, renderedAt);
                }
                monitor();
            });
        };
        monitor();
    }

    /* 处理 Worker 返回的请求状态和编码关键帧事件。 */
    function handleKeyFrameWorkerMessage(event) {
        const message = event.data || {};
        const request = pendingKeyFrameRequest;
        let arrivalLatency;
        let renderedAt;

        if (message.type === "request-error" || message.type === "transform-error") {
            setText(els.keyFrameRequestState, "请求失败", "state-bad");
            log(`关键帧请求失败：${message.error || "unknown error"}`);
            if (keyFrameRequestTimeoutId) {
                window.clearTimeout(keyFrameRequestTimeoutId);
                keyFrameRequestTimeoutId = 0;
            }
            pendingKeyFrameRequest = null;
            updateButtons();
            return;
        }
        if (message.type === "request-complete" && request && message.requestId === request.id) {
            setText(els.keyFrameRequestState, "等待关键帧");
            log("浏览器已处理关键帧请求，等待设备返回关键帧");
            return;
        }
        if (message.type !== "keyframe" || !request || message.requestId !== request.id) {
            return;
        }

        arrivalLatency = Date.now() - request.requestedAt;
        request.keyFrameReceived = true;
        request.arrivalLatency = arrivalLatency;
        request.rtpTimestamp = message.rtpTimestamp;
        els.keyFrameArrivalLatency.textContent = `${arrivalLatency} ms`;
        setText(els.keyFrameRequestState, "关键帧已到达", "state-ok");
        log(`收到请求后的首个编码关键帧：${arrivalLatency}ms`);

        renderedAt = renderedVideoFrames.get(message.rtpTimestamp);
        if (renderedAt !== undefined) {
            completeKeyFrameRender(request, renderedAt);
            return;
        }

        if (typeof els.remoteVideo.requestVideoFrameCallback !== "function") {
            els.keyFrameRenderLatency.textContent = "浏览器不支持统计";
            window.clearTimeout(keyFrameRequestTimeoutId);
            keyFrameRequestTimeoutId = 0;
            pendingKeyFrameRequest = null;
            updateButtons();
        }
    }

    /* 为远端视频 Receiver 安装透传转换器，以便发送请求并观察关键帧。 */
    function attachKeyFrameTest(receiver) {
        let channel;

        closeKeyFrameTest();
        if (!supportsKeyFrameRequest()) {
            log("当前浏览器不支持 RTCRtpScriptTransform，无法主动请求关键帧");
            return;
        }

        try {
            channel = new MessageChannel();
            keyFrameWorker = new Worker(KEYFRAME_WORKER_URL);
            keyFramePort = channel.port1;
            keyFramePort.onmessage = handleKeyFrameWorkerMessage;
            keyFramePort.start();
            receiver.transform = new RTCRtpScriptTransform(
                keyFrameWorker,
                { name: "keyframe-test", port: channel.port2 },
                [channel.port2]);
            videoReceiver = receiver;
            setText(els.keyFrameRequestState, "就绪", "state-ok");
            startRenderedFrameMonitor();
            log("关键帧请求测试接口已就绪");
        } catch (error) {
            log(`初始化关键帧请求测试失败：${error.name || "Error"}: ${error.message}`);
            closeKeyFrameTest();
            setText(els.keyFrameRequestState, "初始化失败", "state-bad");
        }
        updateButtons();
    }

    /* 请求浏览器向设备发送 RTCP 关键帧反馈，并启动到达、出图计时。 */
    function requestRemoteKeyFrame() {
        let requestId;

        if (!keyFramePort || !videoReceiver || pendingKeyFrameRequest) {
            log("关键帧请求失败：视频 Receiver 尚未就绪或已有请求正在进行");
            return;
        }

        requestId = ++keyFrameRequestSequence;
        pendingKeyFrameRequest = {
            id: requestId,
            requestedAt: Date.now(),
            keyFrameReceived: false,
            arrivalLatency: 0,
        };
        els.keyFrameArrivalLatency.textContent = "-";
        els.keyFrameRenderLatency.textContent = "-";
        setText(els.keyFrameRequestState, "正在请求");
        keyFramePort.postMessage({ type: "request-keyframe", requestId });
        log(`发送关键帧请求：request_id=${requestId}`);

        keyFrameRequestTimeoutId = window.setTimeout(() => {
            setText(els.keyFrameRequestState, "5 秒未恢复", "state-bad");
            log("关键帧请求超时：5 秒内未观察到新的编码关键帧和恢复画面");
            pendingKeyFrameRequest = null;
            keyFrameRequestTimeoutId = 0;
            updateButtons();
        }, 5000);
        updateButtons();
    }

    function signalingMessage(type, payload) {
        const message = Object.assign({ type }, payload || {});
        message.version = 1;
        message.session_id = cloudSessionId;
        return message;
    }

    /** 根据页面输入创建 ICE 配置；TURN 密码只传给浏览器，不写入日志。 */
    function buildIceConfiguration() {
        const iceServers = [];
        const stunHost = els.stunHost.value.trim();
        const turnHost = els.turnHost.value.trim();
        const stunPort = Number(els.stunPort.value);
        const turnPort = Number(els.turnPort.value);

        if (stunHost) {
            if (!Number.isInteger(stunPort) || stunPort < 1 || stunPort > 65535) {
                throw new Error("STUN 端口无效");
            }
            iceServers.push({ urls: `stun:${stunHost}:${stunPort}` });
        }
        if (turnHost) {
            if (!Number.isInteger(turnPort) || turnPort < 1 || turnPort > 65535 ||
                !els.turnUser.value.trim() || !els.turnPassword.value) {
                throw new Error("TURN 地址、端口、用户名或密码不完整");
            }
            iceServers.push({
                urls: `turn:${turnHost}:${turnPort}?transport=udp`,
                username: els.turnUser.value.trim(),
                credential: els.turnPassword.value,
            });
        }
        if (els.relayOnly.checked && !turnHost) {
            throw new Error("只用中继模式必须配置 TURN");
        }
        return {
            bundlePolicy: "max-bundle",
            iceServers,
            iceTransportPolicy: els.relayOnly.checked ? "relay" : "all",
        };
    }

    function sendSignaling(type, payload) {
        if (!ws || ws.readyState !== WebSocket.OPEN) {
            log(`信令发送失败：WebSocket 未连接，type=${type}`);
            return;
        }
        if (!cloudSessionId) {
            log(`信令发送失败：云端会话尚未打开，type=${type}`);
            return;
        }

        const message = signalingMessage(type, payload);
        ws.send(JSON.stringify(message));
        log(`信令发送：${JSON.stringify(message)}`);
    }

    function normalizeDescription(message) {
        return {
            type: message.type,
            sdp: message.sdp || message.description || "",
        };
    }

    function normalizeCandidate(message) {
        return {
            candidate: message.candidate,
            sdpMid: message.mid || message.sdpMid,
            sdpMLineIndex: message.sdpMLineIndex,
        };
    }

    /** 从浏览器 WebRTC 统计中读取最终选中的候选对，而非只看收集到的候选。 */
    async function updateSelectedIcePath(peer) {
        let reports;
        let transport;
        let pair;
        let local;
        let remote;

        try {
            reports = await peer.getStats();
            transport = [...reports.values()].find((item) => item.type === "transport" &&
                item.selectedCandidatePairId);
            pair = transport ? reports.get(transport.selectedCandidatePairId) :
                [...reports.values()].find((item) => item.type === "candidate-pair" &&
                    item.nominated && item.state === "succeeded");
            if (!pair) return;
            local = reports.get(pair.localCandidateId);
            remote = reports.get(pair.remoteCandidateId);
            if (pc !== peer || !local || !remote) return;
            setText(els.icePath, `${local.candidateType} → ${remote.candidateType}`, "state-ok");
            log(`实际 ICE 候选对：${local.candidateType} → ${remote.candidateType}`);
        } catch (error) {
            log(`读取 ICE 统计失败：${error.message}`);
        }
    }

    function createPeerConnection() {
        closePeerConnection();

        pc = new RTCPeerConnection(buildIceConfiguration());
        startVideoStatsSampling(pc);

        pendingLocalCandidates = [];
        cloudOfferSent = false;
        pendingRemoteCandidates = [];
        setText(els.pcState, pc.connectionState || "new");
        setText(els.iceState, pc.iceConnectionState || "new");
        setText(els.gatheringState, pc.iceGatheringState || "new");

        pc.onconnectionstatechange = () => {
            const state = pc.connectionState || "unknown";
            setText(els.pcState, state, state === "connected" ? "state-ok" : "");
            log(`PeerConnection 状态：${state}`);
            logVideoDiagnostic(`PeerConnection state=${state}`);
        };

        pc.oniceconnectionstatechange = () => {
            const state = pc.iceConnectionState || "unknown";
            const stateClass = state === "connected" || state === "completed" ? "state-ok" :
                state === "failed" || state === "disconnected" ? "state-bad" : "";
            setText(els.iceState, state, stateClass);
            log(`ICE 状态：${state}`);
            logVideoDiagnostic(`ICE state=${state}`);
            if (state === "connected" || state === "completed") {
                updateSelectedIcePath(pc);
            }
        };

        pc.onicegatheringstatechange = () => {
            const state = pc.iceGatheringState || "unknown";
            setText(els.gatheringState, state, state === "complete" ? "state-ok" : "");
            log(`ICE gathering 状态：${state}`);
        };

        pc.onicecandidate = (event) => {
            if (!event.candidate) {
                log("本地 ICE candidate 收集结束");
                return;
            }

            const payload = {
                candidate: event.candidate.candidate,
                mid: event.candidate.sdpMid,
                sdpMLineIndex: event.candidate.sdpMLineIndex,
            };

            if (!cloudOfferSent) {
                /* 云端协议要求 Offer 先于 candidate；本地收集可以先发生。 */
                pendingLocalCandidates.push(payload);
            } else {
                sendSignaling("candidate", payload);
            }
        };

        pc.ontrack = (event) => {
            if (event.streams && event.streams[0]) {
                els.remoteVideo.srcObject = event.streams[0];
                els.videoHint.textContent = "已收到远端 Track";
                log("收到远端媒体 Track");
            }
            /*
             * 主动创建 Offer 时已经在 addTransceiver() 后安装 Transform。
             * 这里只为收到远端 Offer 等被动协商场景补装，避免同一 Receiver 重复赋值。
             */
            if (event.track.kind === "video" && videoReceiver !== event.receiver) {
                attachKeyFrameTest(event.receiver);
            }
        };

        pc.ondatachannel = (event) => {
            log(`收到远端 DataChannel：${event.channel.label}`);
            bindDataChannel(event.channel);
        };

        return pc;
    }

    function bindDataChannel(channel) {
        dc = channel;
        setText(els.dcState, dc.readyState);
        updateButtons();

        dc.onopen = () => {
            setText(els.dcState, "open", "state-ok");
            log(`DataChannel 已打开：${dc.label}`);
            updateButtons();
        };

        dc.onclose = () => {
            setText(els.dcState, "closed", "state-bad");
            log("DataChannel 已关闭");
            updateButtons();
        };

        dc.onerror = () => {
            setText(els.dcState, "error", "state-bad");
            log("DataChannel 错误");
            updateButtons();
        };

        dc.onmessage = (event) => {
            if (typeof event.data === "string") {
                logIpc("<", event.data);
            } else {
                logIpc("<", `[binary ${event.data.byteLength || 0} bytes]`);
            }
        };
    }

    function closePeerConnection() {
        stopVideoStatsSampling();
        closeKeyFrameTest();
        if (dc) {
            dc.close();
            dc = null;
        }
        if (pc) {
            pc.getSenders().forEach((sender) => {
                if (sender.track) {
                    sender.track.stop();
                }
            });
            pc.close();
            pc = null;
        }
        if (localAudioStream) {
            localAudioStream.getTracks().forEach((track) => track.stop());
            localAudioStream = null;
        }

        pendingLocalCandidates = [];
        cloudOfferSent = false;
        pendingRemoteCandidates = [];
        els.remoteVideo.srcObject = null;
        els.videoHint.textContent = "等待远端 Track";
        els.localSdp.textContent = "";
        els.remoteSdp.textContent = "";
        els.localSdpType.textContent = "-";
        els.remoteSdpType.textContent = "-";
        setText(els.pcState, "closed");
        setText(els.iceState, "closed");
        setText(els.icePath, "-");
        setText(els.gatheringState, "new");
        setText(els.dcState, "closed");
        updateButtons();
    }

    async function startOffer() {
        const peer = createPeerConnection();
        const receiveVideo = els.receiveVideo.checked;
        const sendMicrophone = els.sendMicrophone.checked;
        const enableBrowserAudio3A = els.browserAudio3A.checked;
        let offer;
        let videoTransceiver;
        let microphoneTrack;
        let microphoneAudioConstraints;

        bindDataChannel(peer.createDataChannel("ipc"));
        log("创建本地 DataChannel：ipc");

        if (receiveVideo) {
            /*
             * Transform 必须在媒体接收开始前安装。先取得 video Receiver 并挂载 Worker，
             * 再创建 Offer，避免 ontrack 阶段赋值时接收通路已经进入运行状态。
             */
            videoTransceiver = peer.addTransceiver("video", { direction: "recvonly" });
            attachKeyFrameTest(videoTransceiver.receiver);
            log("已启用视频接收，Offer 将包含 video recvonly m-line");
        } else {
            log("未启用视频接收，Offer 不包含 video m-line");
        }

        /*
         * 麦克风权限必须由用户点击“创建 Offer”后申请。启用时使用 sendrecv，既把浏览器
         * Opus RTP 发给设备，也继续接收设备音频；未启用时保留原来的 recvonly 行为。
        */
        if (sendMicrophone) {
            microphoneAudioConstraints = buildMicrophoneAudioConstraints(enableBrowserAudio3A);
            localAudioStream = await navigator.mediaDevices.getUserMedia({
                audio: microphoneAudioConstraints,
                video: false,
            });
            microphoneTrack = localAudioStream.getAudioTracks()[0];
            if (!microphoneTrack) {
                throw new Error("浏览器未返回可用的麦克风轨道");
            }
            logMicrophoneSettings(microphoneTrack, enableBrowserAudio3A);
            peer.addTransceiver(microphoneTrack, {
                direction: "sendrecv",
                streams: [localAudioStream],
            });
            log("麦克风已启用，Offer 将包含 audio sendrecv m-line");
        } else if (receiveVideo) {
            peer.addTransceiver("audio", { direction: "recvonly" });
            log("麦克风未启用，Offer 将包含 audio recvonly m-line");
        }

        offer = await peer.createOffer();
        await peer.setLocalDescription(offer);

        els.localSdpType.textContent = "offer";
        els.localSdp.textContent = peer.localDescription.sdp;
        sendSignaling("offer", { sdp: peer.localDescription.sdp });
        cloudOfferSent = true;
        /* 先投递 Offer，再按收集顺序释放此前暂存的候选。 */
        pendingLocalCandidates.forEach((candidate) => sendSignaling("candidate", candidate));
        pendingLocalCandidates = [];
    }

    async function handleOffer(message) {
        const peer = createPeerConnection();
        const offer = normalizeDescription(message);

        await peer.setRemoteDescription(offer);
        while (pendingRemoteCandidates.length > 0) {
            await peer.addIceCandidate(pendingRemoteCandidates.shift());
        }
        els.remoteSdpType.textContent = "offer";
        els.remoteSdp.textContent = offer.sdp;

        const answer = await peer.createAnswer();
        await peer.setLocalDescription(answer);

        els.localSdpType.textContent = "answer";
        els.localSdp.textContent = peer.localDescription.sdp;
        sendSignaling("answer", { sdp: peer.localDescription.sdp });
    }

    async function handleAnswer(message) {
        if (!pc) {
            log("忽略 answer：PeerConnection 不存在");
            return;
        }

        const answer = normalizeDescription(message);
        await pc.setRemoteDescription(answer);
        /* candidate 可能先于 Answer 到达；设置远端 SDP 后才提交给 ICE。 */
        while (pendingRemoteCandidates.length > 0) {
            await pc.addIceCandidate(pendingRemoteCandidates.shift());
        }
        els.remoteSdpType.textContent = "answer";
        els.remoteSdp.textContent = answer.sdp;
        log("已设置远端 Answer");
    }

    async function handleCandidate(message) {
        if (!pc || !message.candidate || !(message.mid || message.sdpMid)) {
            log("忽略缺少 PeerConnection、candidate 或 mid 的 ICE 消息");
            return;
        }

        if (!pc.remoteDescription) {
            if (pendingRemoteCandidates.length >= 128) {
                log("远端 ICE 暂存队列已满，丢弃 candidate");
                return;
            }
            pendingRemoteCandidates.push(normalizeCandidate(message));
            return;
        }
        await pc.addIceCandidate(normalizeCandidate(message));
        log(`已添加远端 ICE candidate：${message.candidate}`);
    }

    function sendIpcObject(obj) {
        sendIpc(JSON.stringify(obj));
    }

    function sendIpc(text) {
        if (!dc || dc.readyState !== "open") {
            logIpc("!", "DataChannel 未打开");
            return;
        }
        dc.send(text);
        logIpc(">", text);
    }

    /** 云端认证通过后由用户点击发起 open；opened 返回之前不创建 Offer。 */
    function openCloudSession() {
        const deviceId = els.cloudDeviceId.value.trim();
        const streamId = els.cloudStreamId.value.trim();

        if (!cloudAuthenticated || !deviceId || !streamId || cloudRequestId || cloudSessionId) {
            log("云端会话未认证、标识缺失或已有会话");
            return;
        }
        cloudRequestId = `browser-${Date.now()}-${Math.random().toString(36).slice(2)}`;
        ws.send(JSON.stringify({
            version: 1,
            type: "open",
            request_id: cloudRequestId,
            device_id: deviceId,
            stream_id: streamId,
        }));
        log(`云端打开会话：device_id=${deviceId} stream_id=${streamId}`);
        updateButtons();
    }

    /** 只关闭当前云端会话，不断开浏览器的信令 WebSocket。 */
    function closeCloudSession() {
        if (cloudSessionId && ws &&
            ws.readyState === WebSocket.OPEN) {
            ws.send(JSON.stringify({
                version: 1, type: "close", session_id: cloudSessionId,
                reason: "client_closed",
            }));
        }
        cloudSessionId = "";
        cloudRequestId = "";
        closePeerConnection();
        updateButtons();
    }

    /** 按 request_id 和 session_id 校验云端事件，防止迟到消息串入新会话。 */
    async function handleCloudMessage(message) {
        if (message.version !== 1 || typeof message.type !== "string") {
            log("忽略无效的云端信令版本或类型");
            return;
        }
        if (message.type === "authenticated") {
            cloudAuthenticated = true;
            log("云端浏览器认证成功");
            updateButtons();
            return;
        }
        if (message.type === "error") {
            log(`云端错误：${message.code || "unknown"} ${message.message || ""}`);
            if (message.request_id && message.request_id === cloudRequestId) {
                cloudRequestId = "";
                updateButtons();
            }
            return;
        }
        if (message.type === "opened") {
            if (!cloudRequestId || message.request_id !== cloudRequestId ||
                !message.session_id || message.device_id !== els.cloudDeviceId.value.trim() ||
                message.stream_id !== els.cloudStreamId.value.trim()) {
                log("忽略不匹配的 opened 消息");
                return;
            }
            cloudSessionId = message.session_id;
            cloudRequestId = "";
            log(`云端会话已打开：session_id=${cloudSessionId}`);
            updateButtons();
            try {
                await startOffer();
            } catch (error) {
                log(`创建 Offer 失败：${error.message}`);
                closeCloudSession();
            }
            return;
        }
        if (!cloudSessionId || message.session_id !== cloudSessionId) {
            log(`忽略非当前会话消息：type=${message.type}`);
            return;
        }
        if (message.type === "answer") {
            await handleAnswer(message);
        } else if (message.type === "candidate") {
            await handleCandidate(message);
        } else if (message.type === "close") {
            log(`云端会话关闭：${message.reason || "unknown"}`);
            cloudSessionId = "";
            closePeerConnection();
            updateButtons();
        } else {
            log(`忽略不支持的云端信令：${message.type}`);
        }
    }

    function connectWebSocket() {
        const url = els.wsUrl.value.trim();
        let socket;
        if (!url) {
            log("WebSocket 地址为空");
            return;
        }
        if (!url.endsWith("/browser") || !els.cloudToken.value) {
            log("云端信令需要 /browser 地址及浏览器测试 Token");
            return;
        }

        if (ws) {
            ws.close();
        }

        closeCloudSession();
        cloudAuthenticated = false;
        socket = new WebSocket(url);
        ws = socket;
        setText(els.wsState, "connecting");
        log(`连接 WebSocket：${url}`);
        updateButtons();

        socket.onopen = () => {
            if (ws !== socket) return;
            setText(els.wsState, "open", "state-ok");
            log("WebSocket 已连接");
            updateButtons();
            /* 凭据只在认证消息中发送，不把完整报文打印到页面日志。 */
            socket.send(JSON.stringify({
                version: 1, type: "auth", token: els.cloudToken.value,
            }));
            log("已发送云端浏览器认证请求（Token 已隐藏）");
        };

        socket.onclose = () => {
            if (ws !== socket) return;
            setText(els.wsState, "closed", "state-bad");
            log("WebSocket 已关闭");
            ws = null;
            cloudAuthenticated = false;
            cloudSessionId = "";
            cloudRequestId = "";
            closePeerConnection();
            updateButtons();
        };

        socket.onerror = () => {
            if (ws !== socket) return;
            setText(els.wsState, "error", "state-bad");
            log("WebSocket 错误");
            updateButtons();
        };

        socket.onmessage = async (event) => {
            if (ws !== socket) return;
            if (typeof event.data !== "string") {
                log("忽略非文本信令消息");
                return;
            }

            let message;
            try {
                message = JSON.parse(event.data);
            } catch (error) {
                log(`无效 JSON 信令：${error.message}`);
                return;
            }
            log(`信令接收：${event.data}`);
            try {
                await handleCloudMessage(message);
            } catch (error) {
                log(`处理云端信令失败：${error.message}`);
            }
        };
    }

    /** @brief 将预览目标绑定到当前管理接口所连接的设备。 */
    document.addEventListener("ipcam-management-device", (event) => {
        const { deviceId, streamId } = event.detail;
        if (els.cloudDeviceId.value !== deviceId || els.cloudStreamId.value !== streamId) {
            // 设备或码流变更时，先回收旧的预览会话。
            closeCloudSession();
        }
        els.cloudDeviceId.value = deviceId;
        els.cloudDeviceId.readOnly = true;
        els.cloudStreamId.value = streamId;
        els.cloudStreamId.readOnly = true;
        if (!pc) {
            els.receiveVideo.checked = Boolean(streamId);
        }
        updateButtons();
    });

    els.wsConnectBtn.onclick = connectWebSocket;
    els.wsCloseBtn.onclick = () => {
        if (ws) {
            ws.close();
        }
    };
    els.startBtn.onclick = () => {
        openCloudSession();
    };
    els.resetBtn.onclick = closeCloudSession;
    els.pingBtn.onclick = () => sendIpcObject({ cmd: "ping", ts: Date.now() });
    els.statusBtn.onclick = () => sendIpcObject({ cmd: "get_status", ts: Date.now() });
    els.requestKeyFrameBtn.onclick = requestRemoteKeyFrame;
    els.whiteboardRemoveBtn.onclick = () => recordWhiteboardMarker("remove_whiteboard");
    els.whiteboardReturnBtn.onclick = () => recordWhiteboardMarker("return_whiteboard");
    els.exportStatsBtn.onclick = exportVideoStatsCsv;
    els.clearStatsBtn.onclick = resetVideoDiagnostics;
    els.sendIpcBtn.onclick = () => sendIpc(els.ipcInput.value);
    els.clearIpcBtn.onclick = () => {
        els.ipcLog.textContent = "";
    };
    els.clearLogBtn.onclick = () => {
        els.eventLog.textContent = "";
    };

    setText(els.wsState, "closed");
    setText(els.pcState, "closed");
    setText(els.iceState, "closed");
    setText(els.icePath, "-");
    setText(els.gatheringState, "new");
    setText(els.dcState, "closed");
    setText(els.keyFrameRequestState,
        supportsKeyFrameRequest() ? "等待视频" : "浏览器不支持",
        supportsKeyFrameRequest() ? "" : "state-bad");
    log(`测试页面版本：${BROWSER_TEST_PAGE_VERSION}`);
    updateButtons();
})();
