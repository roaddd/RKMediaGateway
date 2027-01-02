/**
 * @file device-management.js
 * @brief 通过板端同源 HTTP 接口读取设备状态并设置主采集帧率。
 * @details 控制请求由设备异步执行，页面轮询状态确认实际生效。
 */
(function () {
    "use strict";

    const get = (id) => document.getElementById(id);
    const tokenField = get("deviceToken");
    const connectButton = get("deviceConnect");
    const statusText = get("deviceStatus");
    const choice = get("deviceFpsChoice");
    const applyButton = get("deviceFpsApply");
    const feedback = get("deviceFpsFeedback");
    const modeValue = get("deviceFpsMode");
    const targetValue = get("deviceFpsTarget");
    const currentValue = get("deviceFpsCurrent");
    const measuredValue = get("deviceFpsMeasured");

    let token = "";     // 管理令牌只保存在当前页面内存中。
    let timer;          // 下一次状态查询的定时器。
    let status = null;  // 最近一次成功读取的设备状态。
    let pending = null; // 已接收但尚待确认的帧率请求及其等待截止时间。
    let busy = false;   // 正在发送帧率设置请求。
    let reading = false; // 正在读取状态，防止重叠请求。
    let identity = "";  // 最近同步给 WebRTC 页面的设备和码流标识。

    /** @brief 发送带令牌的同源请求，并提取状态或错误描述。 */
    async function request(path, options = {}) {
        const response = await fetch(path, {
            ...options,
            cache: "no-store",
            signal: AbortSignal.timeout(6000),
            headers: { Authorization: `Bearer ${token}`, ...options.headers },
        });
        if (response.status === 401) {
            token = "";
            throw new Error("管理令牌无效，请重新输入");
        }
        const data = await response.json().catch(() => null);
        if (!response.ok || !data) {
            throw new Error(data?.error || "无法连接设备管理接口");
        }
        return data;
    }

    /** @brief 根据在线和请求状态启用页面控件。 */
    function updateControls() {
        connectButton.disabled = busy || reading;
        choice.disabled = !status?.running || status.fps.mode === "disabled" || busy || Boolean(pending);
        applyButton.disabled = choice.disabled || reading;
    }

    /** @brief 更新帧率操作结果和错误样式。 */
    function showFeedback(message, error = false) {
        feedback.textContent = message;
        feedback.classList.toggle("state-bad", error);
    }

    /** @brief 渲染设备状态、同步预览目标并检查帧率是否生效。 */
    function showStatus(data) {
        const fps = data.fps;
        const mode = { auto: "自动", manual: "固定", disabled: "动态帧率关闭" };
        const displayFps = (value) => value > 0 ? `${value} FPS` : "–";
        statusText.textContent = `${data.device_id || "IPC"} · ${data.running ? "已连接" : "视频控制未就绪"}`;
        modeValue.textContent = mode[fps.mode] || "–";
        targetValue.textContent = displayFps(fps.target);
        currentValue.textContent = displayFps(fps.current);
        measuredValue.textContent = fps.measured === null ? "等待测量" : `${fps.measured.toFixed(2)} FPS`;
        if (!status || !status.running) {
            choice.value = fps.mode === "manual" && [15, 30, 60].includes(fps.target) ? String(fps.target) : "auto";
        }
        status = data;

        // 预览与设备管理使用板端返回的同一组设备和码流标识。
        const newIdentity = JSON.stringify([data.device_id, data.stream_id]);
        if (identity !== newIdentity) {
            identity = newIdentity;
            document.dispatchEvent(new CustomEvent("ipcam-management-device", {
                detail: { deviceId: data.device_id, streamId: data.stream_id },
            }));
        }

        if (pending) {
            // 固定档位以业务已提交的当前值为准，自动模式以解除手动覆盖为准。
            const applied = pending.mode === "auto"
                ? fps.mode === "auto"
                : fps.mode === "manual" && fps.target === Number(pending.mode) && fps.current === fps.target;
            if (data.running && applied && !fps.switching) {
                showFeedback(pending.mode === "auto" ? "已恢复自动帧率" : `已生效 · ${fps.current} FPS`);
                pending = null;
            } else if (Date.now() >= pending.deadline) {
                showFeedback("尚未确认帧率生效，请查看设备当前状态", true);
                pending = null;
            }
        }
    }

    /** @brief 串行读取状态，并在等待切换时提高查询频率。 */
    async function refresh() {
        clearTimeout(timer);
        if (!token || reading) {
            return;
        }
        reading = true;
        updateControls();
        try {
            showStatus(await request("/api/v1/status"));
        } catch (error) {
            status = null;
            statusText.textContent = error.message;
            modeValue.textContent = "–";
            targetValue.textContent = "–";
            currentValue.textContent = "–";
            measuredValue.textContent = "–";
            if (!token || (pending && Date.now() >= pending.deadline)) {
                pending = null;
                showFeedback("尚未确认设备操作结果", true);
            }
        } finally {
            reading = false;
            updateControls();
            if (token && !busy) {
                timer = setTimeout(refresh, pending ? 700 : 2500);
            }
        }
    }

    /** @brief 接收用户输入的令牌，并触发首次设备状态查询。 */
    get("deviceLogin").addEventListener("submit", (event) => {
        event.preventDefault();
        if (busy || reading) {
            return;
        }
        token = tokenField.value.trim();
        tokenField.value = "";
        status = null;
        showFeedback("");
        refresh();
    });

    /** @brief 提交选中的帧率，收到接收结果后进入状态确认阶段。 */
    get("deviceFpsForm").addEventListener("submit", async (event) => {
        event.preventDefault();
        if (!status?.running || busy || reading || pending) {
            return;
        }
        const mode = choice.value;
        busy = true;
        clearTimeout(timer);
        updateControls();
        try {
            await request("/api/v1/video/fps", {
                method: "POST",
                headers: { "Content-Type": "application/json" },
                body: JSON.stringify({ mode }),
            });
            pending = { mode, deadline: Date.now() + 15000 };
            showFeedback("设备已接收，正在确认帧率状态");
        } catch (error) {
            showFeedback(error.message, true);
            if (!token) {
                status = null;
            }
        } finally {
            busy = false;
            updateControls();
            refresh();
        }
    });
}());
