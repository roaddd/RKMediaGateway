/**
 * @file ipcamWeb.cpp
 * @brief 基于 libevent 的设备管理 HTTP 服务。
 * @details 提供同源静态页面与管理接口，解析请求后通过 IPC 业务接口提交操作。
 */
#include "ipcamWeb.h"
#include "ipcamManagement.h"
#include "logger.h"

#include <event2/buffer.h>
#include <event2/event.h>
#include <event2/http.h>
#include <event2/util.h>
#include <openssl/crypto.h>

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <memory>
#include <pthread.h>
#include <regex>
#include <sstream>
#include <string>
#ifndef _WIN32
#include <sys/socket.h>
#endif

namespace {

constexpr char status_path[] = "/api/v1/status";  /* 状态读取路由。 */
constexpr char fps_path[] = "/api/v1/video/fps";  /* 主采集帧率设置路由。 */
constexpr auto invalid_socket = static_cast<evutil_socket_t>(-1); /* 未分配的通知描述符。 */

struct WebAsset {
    const char *uri;          /* 浏览器可访问的固定路径。 */
    const char *file;         /* 静态资源目录下的固定文件名。 */
    const char *content_type; /* 响应的 MIME 类型。 */
};

/* 请求路径只用于查找已登记资源，文件路径来自固定列表。 */
constexpr WebAsset web_assets[] = {
    {"/", "index.html", "text/html; charset=utf-8"},
    {"/index.html", "index.html", "text/html; charset=utf-8"},
    {"/app.js", "app.js", "text/javascript; charset=utf-8"},
    {"/device-management.js", "device-management.js", "text/javascript; charset=utf-8"},
    {"/keyframe-worker.js", "keyframe-worker.js", "text/javascript; charset=utf-8"},
    {"/style.css", "style.css", "text/css; charset=utf-8"},
};

/** @brief 转义字符串中的 JSON 特殊字符和低位控制字符。 */
std::string json_string(const char *text)
{
    constexpr char hex[] = "0123456789abcdef";
    std::string value = "\"";
    for (const auto *p = reinterpret_cast<const unsigned char *>(text); *p; ++p)
    {
        if (*p == '"' || *p == '\\')
            value += '\\';
        if (*p < 0x20)
        {
            value += "\\u00";
            value += hex[*p >> 4];
            value += hex[*p & 0x0f];
        }
        else
        {
            value += static_cast<char>(*p);
        }
    }
    return value + '"';
}

/** @brief 发送固定 MIME 类型的响应并设置通用响应头。 */
void send_reply(evhttp_request *request, int status, const char *type, const std::string &payload)
{
    std::unique_ptr<evbuffer, decltype(&evbuffer_free)> body(evbuffer_new(), evbuffer_free);
    if (!body || evbuffer_add(body.get(), payload.data(), payload.size()) != 0)
    {
        evhttp_send_error(request, 500, nullptr);
        return;
    }
    auto *headers = evhttp_request_get_output_headers(request);
    evhttp_add_header(headers, "Content-Type", type);
    evhttp_add_header(headers, "Cache-Control", "no-store");
    evhttp_add_header(headers, "X-Content-Type-Options", "nosniff");
    evhttp_add_header(headers, "X-Frame-Options", "DENY");
    evhttp_send_reply(request, status, nullptr, body.get());
}

/** @brief 发送 UTF-8 JSON 响应。 */
void send_json(evhttp_request *request, int status, const std::string &payload)
{
    send_reply(request, status, "application/json; charset=utf-8", payload);
}

/** @brief 按统一格式返回可由页面展示的错误。 */
void send_error(evhttp_request *request, int status, const char *message)
{
    send_json(request, status, "{\"error\":" + json_string(message) + "}");
}

/** @brief 解析单项帧率设置，返回档位、自动模式 0 或无效请求 -1。 */
int parse_fps_request(evhttp_request *request)
{
    /* 第一版只接受一个 mode 字段。限制报文长度，并拒绝重复或额外字段。 */
    static const std::regex schema(R"fps(\s*\{\s*"mode"\s*:\s*"(auto|15|30|60)"\s*\}\s*)fps");
    const char *type = evhttp_find_header(evhttp_request_get_input_headers(request), "Content-Type");
    if (!type || std::strcmp(type, "application/json") != 0)
        return -1;

    auto *body = evhttp_request_get_input_buffer(request);
    const size_t length = evbuffer_get_length(body);
    char raw[64];
    std::cmatch fields;
    if (!length || length > sizeof(raw) || evbuffer_copyout(body, raw, length) != static_cast<ev_ssize_t>(length) ||
        !std::regex_match(static_cast<const char *>(raw), static_cast<const char *>(raw) + length, fields, schema))
        return -1;

    const std::string mode = fields[1].str();
    return mode == "auto" ? 0 : std::stoi(mode);
}

} // namespace

/** @brief Web 服务持有的配置、libevent 和线程资源。 */
struct IpCamWebServer {
    IpCam *ipcam = nullptr;             /* 借用业务实例，退出 Web 线程后才可销毁。 */
    std::string authorization;         /* 完整 Bearer 请求头的预期值。 */
    std::string asset_dir;             /* 板端 Web 静态资源目录。 */
    event_base *base = nullptr;        /* Web 线程独占的事件循环。 */
    evhttp *http = nullptr;            /* HTTP 监听和连接管理实例。 */
    event *stop_event = nullptr;       /* 事件循环退出通知。 */
    evutil_socket_t stop_pair[2] = {invalid_socket, invalid_socket}; /* 只用于进程内线程退出。 */
    pthread_t worker{};                /* HTTP 事件线程。 */
    bool worker_started = false;       /* 线程已创建时负责 join。 */

    /** @brief 通知并回收 Web 线程，再释放事件资源。 */
    ~IpCamWebServer()
    {
        /* 关闭通知写端，使 Web 线程在自己的事件循环中处理退出。 */
        if (stop_pair[1] != invalid_socket)
            evutil_closesocket(stop_pair[1]);
        if (worker_started)
            pthread_join(worker, nullptr);
        if (stop_event)
            event_free(stop_event);
        if (stop_pair[0] != invalid_socket)
            evutil_closesocket(stop_pair[0]);
        if (http)
            evhttp_free(http);
        if (base)
            event_base_free(base);
    }
};

namespace {

/** @brief 读取 IPC 业务快照并返回设备和帧率状态。 */
void serve_status(evhttp_request *request, IpCam *ipcam)
{
    const char *device_id = "";
    const char *stream_id = "";
    const auto fps = ipcam_get_fps_status(ipcam);
    ipcam_get_webrtc_identity(ipcam, &device_id, &stream_id);
    std::ostringstream body;
    body.imbue(std::locale::classic());
    body << std::boolalpha << "{\"device_id\":" << json_string(device_id)
         << ",\"stream_id\":" << json_string(stream_id)
         << ",\"running\":" << static_cast<bool>(fps.ready)
         << ",\"fps\":{\"mode\":\"" << (fps.manual ? "manual" : (fps.enabled ? "auto" : "disabled"))
         << "\",\"target\":" << fps.target_fps << ",\"current\":" << fps.current_fps
         << ",\"switching\":" << static_cast<bool>(fps.switching) << ",\"measured\":";
    if (fps.measured_valid && std::isfinite(fps.measured_fps))
        body << std::fixed << std::setprecision(2) << fps.measured_fps;
    else
        body << "null";
    body << "}}";
    send_json(request, 200, body.str());
}

/** @brief 将合法的帧率设置转交给业务模块，返回请求接收结果。 */
void serve_fps(evhttp_request *request, IpCam *ipcam)
{
    const int fps = parse_fps_request(request);
    if (fps < 0)
    {
        send_error(request, 400, "expected a JSON mode of auto, 15, 30 or 60");
        return;
    }
    const auto result = ipcam_request_capture_fps(ipcam, fps);
    if (result.code == IPCAM_FPS_ACCEPTED)
    {
        send_json(request, 202, "{\"accepted\":true}");
    }
    else if (result.code == IPCAM_FPS_UNSUPPORTED)
    {
        const std::string message = std::string(ipcam_fps_request_message(result.code)) + ": " +
                                    media_video_capability_code_string(result.validation.code);
        send_error(request, 409, message.c_str());
    }
    else
    {
        send_error(request, result.code == IPCAM_FPS_NOT_READY ? 503 : 409,
                   ipcam_fps_request_message(result.code));
    }
}

/** @brief 匹配管理路由、校验访问令牌，或返回对应的静态文件。 */
void handle_request(evhttp_request *request, void *context)
{
    const auto &server = *static_cast<IpCamWebServer *>(context);
    const auto *parsed = evhttp_request_get_evhttp_uri(request);
    const char *uri = parsed ? evhttp_uri_get_path(parsed) : nullptr;
    const std::string path = uri && *uri ? uri : "/";
    const auto method = evhttp_request_get_command(request);

    /* 管理请求进入业务前统一检查鉴权和请求方法。 */
    if (path == status_path || path == fps_path)
    {
        const char *auth = evhttp_find_header(evhttp_request_get_input_headers(request), "Authorization");
        if (!auth || std::strlen(auth) != server.authorization.size() ||
            CRYPTO_memcmp(auth, server.authorization.data(), server.authorization.size()) != 0)
        {
            evhttp_add_header(evhttp_request_get_output_headers(request), "WWW-Authenticate", "Bearer");
            send_error(request, 401, "management token required");
        }
        else if (path == status_path && method == EVHTTP_REQ_GET)
            serve_status(request, server.ipcam);
        else if (path == fps_path && method == EVHTTP_REQ_POST)
            serve_fps(request, server.ipcam);
        else
        {
            evhttp_add_header(evhttp_request_get_output_headers(request), "Allow", path == status_path ? "GET" : "POST");
            send_error(request, 405, "method not allowed");
        }
        return;
    }

    if (method == EVHTTP_REQ_GET)
    {
        for (const auto &asset : web_assets)
        {
            if (path != asset.uri)
                continue;
            std::ifstream file(server.asset_dir + '/' + asset.file, std::ios::binary);
            if (!file)
                break;
            const std::string payload((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            send_reply(request, 200, asset.content_type, payload);
            return;
        }
    }
    send_error(request, 404, "route not found");
}

/** @brief 在 Web 线程中结束 libevent 循环。 */
void stop_loop(evutil_socket_t, short, void *context)
{
    event_base_loopbreak(static_cast<event_base *>(context));
}

/** @brief HTTP 线程入口，由 libevent 分派连接和请求。 */
void *run_loop(void *context)
{
    if (event_base_dispatch(static_cast<event_base *>(context)) < 0)
        LOG_ERROR("[WEB] libevent dispatch failed");
    return nullptr;
}

} // namespace

/** @brief 校验运行参数、开启本地监听并启动事件线程。 */
IpCamWebServer *ipcam_web_start(IpCam *ipcam)
{
    const char *token = std::getenv("RK_IPCAM_WEB_TOKEN");
    if (!token || !*token)
        return nullptr;
    if (std::strlen(token) < 24 || std::strspn(token, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::strlen(token))
    {
        LOG_WARN("[WEB] RK_IPCAM_WEB_TOKEN must contain at least 24 URL-safe characters");
        return nullptr;
    }

    unsigned int port = 8081;
    if (const char *value = std::getenv("RK_IPCAM_WEB_PORT"))
    {
        const auto end = value + std::strlen(value);
        const auto parsed = std::from_chars(value, end, port);
        if (parsed.ec != std::errc() || parsed.ptr != end || !port || port > 65535)
        {
            LOG_WARN("[WEB] invalid RK_IPCAM_WEB_PORT");
            return nullptr;
        }
    }
    try
    {
        auto server = std::make_unique<IpCamWebServer>();
        server->ipcam = ipcam;
        server->authorization = std::string("Bearer ") + token;
        const char *dir = std::getenv("RK_IPCAM_WEB_DIR");
        server->asset_dir = dir && *dir ? dir : "web";
        std::ifstream page(server->asset_dir + "/index.html");
        if (!page)
        {
            LOG_WARN("[WEB] index.html is missing from %s", server->asset_dir.c_str());
            return nullptr;
        }

        /* 先完成监听和回调注册，线程启动后由它单独使用 libevent 对象。 */
        server->base = event_base_new();
        if (!server->base)
        {
            LOG_WARN("[WEB] could not create libevent context");
            return nullptr;
        }
        server->http = evhttp_new(server->base);
        if (!server->http || evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, server->stop_pair) != 0)
        {
            LOG_WARN("[WEB] could not initialize HTTP event loop");
            return nullptr;
        }
        server->stop_event = event_new(server->base, server->stop_pair[0], EV_READ, stop_loop, server->base);
        if (!server->stop_event || event_add(server->stop_event, nullptr) != 0 ||
            evhttp_bind_socket(server->http, "127.0.0.1", static_cast<ev_uint16_t>(port)) != 0)
        {
            LOG_WARN("[WEB] could not listen on 127.0.0.1:%u", port);
            return nullptr;
        }
        evhttp_set_timeout(server->http, 5);
        evhttp_set_max_headers_size(server->http, 4096);
        evhttp_set_max_body_size(server->http, 64);
        evhttp_set_allowed_methods(server->http, EVHTTP_REQ_GET | EVHTTP_REQ_POST);
        evhttp_set_gencb(server->http, handle_request, server.get());
        const int thread_result = pthread_create(&server->worker, nullptr, run_loop, server->base);
        if (thread_result != 0)
        {
            LOG_WARN("[WEB] could not start event-loop thread: %d", thread_result);
            return nullptr;
        }
        server->worker_started = true;
        LOG_INFO("[WEB] listening on 127.0.0.1:%u", port);
        return server.release();
    }
    catch (const std::exception &error)
    {
        LOG_WARN("[WEB] could not start: %s", error.what());
        return nullptr;
    }
}

/** @brief 回收 Web 服务，并阻止它继续访问 IPC 业务实例。 */
void ipcam_web_stop(IpCamWebServer *server)
{
    delete server;
}
