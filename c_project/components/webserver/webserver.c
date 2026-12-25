#include "webserver.h"
#include "request_parser.h"
#include "static_files.h"
#include "template_engine.h"
#include "mime_types.h"
#include "json_helpers.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>

static const char *TAG = "webserver";

#define MAX_ROUTES 128
/* Request handling: a fixed pool of WORKER_COUNT worker tasks, created once
 * and never deleted, handles requests; idle keep-alive connections wait in
 * the accept loop (server_task, via select()) and cost no task or stack.
 *
 * This replaced one task per connection, created on accept and deleted when
 * the connection closed. Every open connection (including ones sitting idle
 * in keep-alive) held a 12KB stack, and creating/freeing up to six of them
 * per page load, interleaved with WiFi/lwip buffers, fragmented internal
 * RAM until no 12KB block existed even with 30KB+ free ("Failed to spawn
 * client task", pages failing to load). Fixed stacks can't fragment.
 *
 * WORKER_STACK_SIZE is sized for the heaviest page renders (e.g. /setup).
 * Template includes nest only ~3 deep at peak (setup.html -> base_head.html
 * -> imports.html; the dozen summary includes in setup.html are sequential
 * and unwind between each), so a handful of template_engine.c stack frames
 * with their 256-512 byte local buffers is the real ceiling - a few KB.
 * 12KB leaves ~4x margin (checked via uxTaskGetStackHighWaterMark, logged
 * below when headroom runs low).
 *
 * Stacks MUST be internal RAM, not PSRAM: a handler that writes settings
 * runs flash operations, which disable the cache PSRAM is accessed
 * through. */
#define WORKER_STACK_SIZE 12288
/* Requests are served from RAM (asset_cache) and finish in milliseconds, so
 * a few workers keep up with a page load's burst of parallel requests; one
 * handler that blocks for long (an OTA install) still leaves the rest.
 * Costs WORKER_COUNT * WORKER_STACK_SIZE = 48KB of internal RAM, reserved
 * once (less than the 72KB the old per-connection tasks peaked at). */
#define WORKER_COUNT 4
/* Open connections the accept loop tracks between requests. Browsers open
 * up to 6 per host; lwIP has 16 sockets in total (CONFIG_LWIP_MAX_SOCKETS),
 * shared with the listen socket, DNS, OTA and the rest. When full, the
 * longest-idle connection is closed to make room (the browser reopens). */
#define MAX_OPEN_CONNECTIONS 8
/* How long a worker waits for the rest of a request once its first bytes
 * arrive, and how long an idle keep-alive connection is kept open. */
#define REQUEST_READ_TIMEOUT_SEC 3
#define KEEPALIVE_IDLE_SEC 5

typedef struct {
    http_method_t method;
    char path[256];
    route_handler_t handler;
} route_entry_t;

static route_entry_t routes[MAX_ROUTES];
static int route_count = 0;
static SemaphoreHandle_t route_mutex = NULL;
static int server_socket = -1;
static volatile bool server_running = false;
static TaskHandle_t server_task_handle = NULL;

/* Where a GET for an unknown path is redirected instead of getting a 404
 * (NULL = plain 404). Set while the device is its own access point: phones'
 * connectivity probes (/generate_204, /hotspot-detect.html, ...) then land
 * on the home page instead of a 404. */
static char fallback_redirect[64] = "";
/* Sockets with a request waiting, from the accept loop to the workers; and
 * keep-alive sockets handed back by the workers after a request. */
static QueueHandle_t ready_queue = NULL;
static QueueHandle_t return_queue = NULL;
static bool workers_started = false;

void webserver_add_route(http_method_t method, const char *path, route_handler_t handler)
{
    if (route_count >= MAX_ROUTES) {
        ESP_LOGE(TAG, "Route table full");
        return;
    }

    if (!route_mutex) {
        route_mutex = xSemaphoreCreateMutex();
        if (!route_mutex) {
            ESP_LOGE(TAG, "Failed to create route_mutex");
            return;
        }
    }

    xSemaphoreTake(route_mutex, portMAX_DELAY);
    routes[route_count].method = method;
    strncpy(routes[route_count].path, path, sizeof(routes[route_count].path) - 1);
    routes[route_count].handler = handler;
    route_count++;
    xSemaphoreGive(route_mutex);
}

void webserver_add_route_both(const char *path, route_handler_t get_handler,
                              route_handler_t post_handler)
{
    if (get_handler) {
        webserver_add_route(HTTP_METHOD_GET, path, get_handler);
    }
    if (post_handler) {
        webserver_add_route(HTTP_METHOD_POST, path, post_handler);
    }
}

/**
 * Find a route handler for the given method and path.
 *
 * Tolerates trailing slash differences.
 */
static route_handler_t find_route(http_method_t method, const char *path)
{
    xSemaphoreTake(route_mutex, portMAX_DELAY);

    for (int i = 0; i < route_count; i++) {
        if (routes[i].method != method) {
            continue;
        }

        /* Exact match */
        if (strcmp(routes[i].path, path) == 0) {
            route_handler_t handler = routes[i].handler;
            xSemaphoreGive(route_mutex);
            return handler;
        }

        /* Trailing slash tolerance */
        size_t path_len = strlen(path);
        size_t route_len = strlen(routes[i].path);

        if (path_len == route_len + 1 && path[path_len - 1] == '/' &&
            strncmp(routes[i].path, path, route_len) == 0) {
            route_handler_t handler = routes[i].handler;
            xSemaphoreGive(route_mutex);
            return handler;
        }

        if (route_len == path_len + 1 && routes[i].path[route_len - 1] == '/' &&
            strncmp(routes[i].path, path, path_len) == 0) {
            route_handler_t handler = routes[i].handler;
            xSemaphoreGive(route_mutex);
            return handler;
        }
    }

    xSemaphoreGive(route_mutex);
    return NULL;
}

/**
 * Send a complete HTTP response over the socket.
 */
static void send_response(int sock, http_response_t *resp, bool keep_alive)
{
    if (!resp) {
        return;
    }

    char header_buf[1024];
    int header_len;

    if (resp->file_path) {
        /* File response — stream from disk */
        FILE *f = fopen(resp->file_path, "r");
        if (!f) {
            header_len = snprintf(header_buf, sizeof(header_buf),
                "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            send(sock, header_buf, header_len, 0);
            return;
        }

        fseek(f, 0, SEEK_END);
        long file_size = ftell(f);
        fseek(f, 0, SEEK_SET);

        header_len = snprintf(header_buf, sizeof(header_buf),
            "HTTP/1.1 %d %s\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %ld\r\n"
            "Connection: %s\r\n",
            resp->status_code, resp->reason,
            resp->content_type,
            file_size,
            keep_alive ? "keep-alive" : "close");

        /* Add extra headers */
        if (resp->headers) {
            cJSON *h = resp->headers->child;
            while (h) {
                header_len += snprintf(header_buf + header_len,
                    sizeof(header_buf) - header_len,
                    "%s: %s\r\n", h->string, h->valuestring);
                h = h->next;
            }
        }

        header_len += snprintf(header_buf + header_len,
            sizeof(header_buf) - header_len, "\r\n");
        send(sock, header_buf, header_len, 0);

        /* Stream file in chunks */
        char chunk[4096];
        size_t bytes_read;
        while ((bytes_read = fread(chunk, 1, sizeof(chunk), f)) > 0) {
            send(sock, chunk, bytes_read, 0);
        }
        fclose(f);

    } else {
        /* Body response */
        size_t body_len = resp->body_len;
        if (resp->body && body_len == 0) {
            body_len = strlen(resp->body);
        }

        header_len = snprintf(header_buf, sizeof(header_buf),
            "HTTP/1.1 %d %s\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %zu\r\n"
            "Connection: %s\r\n",
            resp->status_code, resp->reason,
            resp->content_type,
            body_len,
            keep_alive ? "keep-alive" : "close");

        /* Add extra headers */
        if (resp->headers) {
            cJSON *h = resp->headers->child;
            while (h) {
                header_len += snprintf(header_buf + header_len,
                    sizeof(header_buf) - header_len,
                    "%s: %s\r\n", h->string, h->valuestring);
                h = h->next;
            }
        }

        header_len += snprintf(header_buf + header_len,
            sizeof(header_buf) - header_len, "\r\n");

        send(sock, header_buf, header_len, 0);

        if (resp->body && body_len > 0) {
            send(sock, resp->body, body_len, 0);
        }
    }
}

static const char *http_method_name(http_method_t method)
{
    switch (method) {
        case HTTP_METHOD_GET:    return "GET";
        case HTTP_METHOD_POST:   return "POST";
        case HTTP_METHOD_PUT:    return "PUT";
        case HTTP_METHOD_DELETE: return "DELETE";
        default:                 return "?";
    }
}

/**
 * Read and answer one request on client_sock. Returns true if the
 * connection should stay open for another request (keep-alive).
 */
static bool handle_one_request(int client_sock)
{
    char client_ip[16] = "?";
    struct sockaddr_in peer_addr;
    socklen_t peer_len = sizeof(peer_addr);
    if (getpeername(client_sock, (struct sockaddr *)&peer_addr, &peer_len) == 0) {
        /* _r: inet_ntoa()'s static buffer isn't safe with several workers. */
        inet_ntoa_r(peer_addr.sin_addr, client_ip, sizeof(client_ip));
    }

    /* Parse request */
    http_request_t *req = request_parse(client_sock);
    if (!req) {
        return false; /* Connection closed, timed out or malformed */
    }

    /* The server was stopped (port 80 handed to the WiFi setup portal)
     * while this keep-alive connection sat open. Close without
     * answering: the browser retries on a new connection, which reaches
     * whatever now owns the port. */
    if (!server_running) {
        request_free(req);
        return false;
    }

    http_response_t *resp = NULL;

    /* Determine keep-alive default from HTTP version, matching
     * lib/webserver.py's _read_request: HTTP/1.1 defaults to keep-alive
     * unless "Connection: close"; anything else (HTTP/1.0) defaults to
     * close unless "Connection: keep-alive". */
    const char *conn = req->headers ? json_get_string(req->headers, "connection", "") : "";
    bool keep_alive;
    if (req->is_http_1_1) {
        keep_alive = strcasecmp(conn, "close") != 0;
    } else {
        keep_alive = strcasecmp(conn, "keep-alive") == 0;
    }

    /* Try to find a route handler */
    route_handler_t handler = find_route(req->method, req->path);

    if (handler) {
        resp = handler(req);
    } else if (req->method == HTTP_METHOD_GET) {
        /* Try static file */
        const char *if_none_match = NULL;
        if (req->headers) {
            cJSON *inm = cJSON_GetObjectItem(req->headers, "if-none-match");
            if (inm && inm->valuestring) {
                if_none_match = inm->valuestring;
            }
        }
        resp = static_file_serve(req->path, if_none_match);
        if (!resp) {
            if (strcmp(req->path, "/") == 0 || strcmp(req->path, "/index.html") == 0) {
                /* lib/webserver.py's _load_index() falls back to a
                 * hardcoded placeholder page (200 OK) instead of 404 when
                 * www/index.html is missing from the filesystem, and
                 * sends it with the negotiated keep-alive state — unlike
                 * the genuine-404 paths below, which always force the
                 * connection closed. */
                resp = response_create(200, "text/html",
                                        "<html><body><h1>OK</h1></body></html>");
            } else if (fallback_redirect[0]) {
                resp = response_redirect(fallback_redirect);
                keep_alive = false;
            } else {
                resp = response_create(404, "text/html", "<h1>404 Not Found</h1>");
                keep_alive = false;
            }
        }
    } else {
        resp = response_create(404, "text/html", "<h1>404 Not Found</h1>");
        keep_alive = false;
    }

    if (resp) {
        ESP_LOGI(TAG, "%s %s %s -> %d", client_ip, http_method_name(req->method),
                 req->path, resp->status_code);
        send_response(client_sock, resp, keep_alive);
        response_free(resp);
    } else {
        /* Route handler returned NULL: lib/webserver.py's _send_result
         * treats a None handler return value as 204 No Content rather
         * than sending nothing at all — an empty reply would otherwise
         * leave the client with no response bytes for a request it made. */
        ESP_LOGI(TAG, "%s %s %s -> 204", client_ip, http_method_name(req->method), req->path);
        http_response_t *no_content = response_create(204, "text/plain", NULL);
        if (no_content) {
            strncpy(no_content->reason, "No Content", sizeof(no_content->reason) - 1);
            send_response(client_sock, no_content, keep_alive);
            response_free(no_content);
        }
    }

    request_free(req);
    return keep_alive;
}

/**
 * Worker: takes sockets that have a request waiting, answers one request,
 * then hands keep-alive connections back to the accept loop. Runs forever,
 * across webserver_stop()/webserver_start().
 */
static void worker_task(void *pvParameters)
{
    (void)pvParameters;
    size_t lowest_headroom = WORKER_STACK_SIZE;

    for (;;) {
        int client_sock;
        if (xQueueReceive(ready_queue, &client_sock, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        bool keep_alive = handle_one_request(client_sock);
        if (!(keep_alive && server_running &&
              xQueueSend(return_queue, &client_sock, 0) == pdTRUE)) {
            close(client_sock);
        }

        /* Warn when a request came close to overflowing the stack, so an
         * undersized WORKER_STACK_SIZE shows up as a log line rather than a
         * corruption crash (once per new low, not on every request). */
        size_t headroom = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
        if (headroom < 2048 && headroom < lowest_headroom) {
            ESP_LOGW(TAG, "Worker stack low: %u bytes headroom (raise WORKER_STACK_SIZE)",
                     (unsigned)headroom);
        }
        if (headroom < lowest_headroom) lowest_headroom = headroom;
    }
}

/* Connections the accept loop holds between requests. */
typedef struct {
    int sock;
    TickType_t idle_since;
} open_conn_t;

/* Close the longest-idle connection to make room for a new one. */
static void drop_oldest_conn(open_conn_t *conns, int *count)
{
    int oldest = 0;
    for (int i = 1; i < *count; i++) {
        if ((TickType_t)(conns[i].idle_since - conns[oldest].idle_since) > (TickType_t)0x7FFFFFFF) {
            oldest = i;
        }
    }
    close(conns[oldest].sock);
    conns[oldest] = conns[--(*count)];
}

static void add_conn(open_conn_t *conns, int *count, int sock)
{
    if (*count >= MAX_OPEN_CONNECTIONS) {
        drop_oldest_conn(conns, count);
    }
    conns[*count].sock = sock;
    conns[*count].idle_since = xTaskGetTickCount();
    (*count)++;
}

/**
 * Server accept loop task. Accepts connections and watches every open one
 * with select(); when one has a request waiting it goes to a worker (see
 * worker_task), and comes back here afterwards if it's keep-alive.
 */
static void server_task(void *pvParameters)
{
    /* The task owns its listening socket and closes it on the way out, so
     * webserver_stop() never closes a socket another task is blocked in. */
    int listen_sock = (int)(intptr_t)pvParameters;
    ESP_LOGI(TAG, "Server accept loop started");

    open_conn_t conns[MAX_OPEN_CONNECTIONS];
    int conn_count = 0;

    while (server_running) {
        /* Take back connections the workers have finished a request on. */
        int returned;
        while (xQueueReceive(return_queue, &returned, 0) == pdTRUE) {
            add_conn(conns, &conn_count, returned);
        }

        /* Close connections that have sat idle too long. */
        TickType_t now = xTaskGetTickCount();
        for (int i = conn_count - 1; i >= 0; i--) {
            if (now - conns[i].idle_since > pdMS_TO_TICKS(KEEPALIVE_IDLE_SEC * 1000)) {
                close(conns[i].sock);
                conns[i] = conns[--conn_count];
            }
        }

        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(listen_sock, &read_fds);
        int max_fd = listen_sock;
        for (int i = 0; i < conn_count; i++) {
            FD_SET(conns[i].sock, &read_fds);
            if (conns[i].sock > max_fd) max_fd = conns[i].sock;
        }

        /* Short timeout: connections handed back by workers are only picked
         * up between select() calls. */
        struct timeval tv = { .tv_sec = 0, .tv_usec = 50 * 1000 };
        int ready = select(max_fd + 1, &read_fds, NULL, NULL, &tv);
        if (ready < 0) {
            if (server_running && errno != EINTR) {
                ESP_LOGW(TAG, "select() failed (errno %d), retrying...", errno);
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            continue;
        }
        if (ready == 0 || !server_running) {
            continue;
        }

        /* Requests waiting on open connections go to the workers. */
        for (int i = conn_count - 1; i >= 0; i--) {
            if (!FD_ISSET(conns[i].sock, &read_fds)) continue;
            int sock = conns[i].sock;
            conns[i] = conns[--conn_count];
            /* ready_queue holds every socket that can exist, so this only
             * fails if something is badly wrong; don't leak the socket. */
            if (xQueueSend(ready_queue, &sock, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGW(TAG, "Request queue full, dropping connection");
                close(sock);
            }
        }

        if (FD_ISSET(listen_sock, &read_fds)) {
            struct sockaddr_in client_addr;
            socklen_t client_len = sizeof(client_addr);
            int client_sock = accept(listen_sock, (struct sockaddr *)&client_addr, &client_len);
            if (client_sock >= 0) {
                /* Blocking, with a read timeout, for the worker's request
                 * parsing (the listen socket itself is non-blocking). */
                int flags = fcntl(client_sock, F_GETFL, 0);
                if (flags >= 0) fcntl(client_sock, F_SETFL, flags & ~O_NONBLOCK);
                struct timeval timeout = { .tv_sec = REQUEST_READ_TIMEOUT_SEC, .tv_usec = 0 };
                setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                add_conn(conns, &conn_count, client_sock);
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                ESP_LOGW(TAG, "Accept failed (errno %d)", errno);
            }
        }
    }

    for (int i = 0; i < conn_count; i++) {
        close(conns[i].sock);
    }
    int leftover;
    while (xQueueReceive(return_queue, &leftover, 0) == pdTRUE) {
        close(leftover);
    }
    close(listen_sock);
    ESP_LOGI(TAG, "Server accept loop stopped");
    server_task_handle = NULL;
    vTaskDelete(NULL);
}


esp_err_t webserver_start(int port)
{
    if (server_running) {
        return ESP_OK;
    }

    if (!route_mutex) {
        route_mutex = xSemaphoreCreateMutex();
        if (!route_mutex) {
            ESP_LOGE(TAG, "Failed to create route_mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    /* Queues and workers are created once and kept across stop/start (the
     * WiFi setup portal stops and restarts the server). */
    if (!ready_queue) {
        ready_queue = xQueueCreate(MAX_OPEN_CONNECTIONS + WORKER_COUNT, sizeof(int));
        return_queue = xQueueCreate(MAX_OPEN_CONNECTIONS + WORKER_COUNT, sizeof(int));
        if (!ready_queue || !return_queue) {
            ESP_LOGE(TAG, "Failed to create request queues");
            return ESP_ERR_NO_MEM;
        }
    }
    if (!workers_started) {
        int created = 0;
        for (int i = 0; i < WORKER_COUNT; i++) {
            char name[16];
            snprintf(name, sizeof(name), "http_worker%d", i);
            if (xTaskCreate(worker_task, name, WORKER_STACK_SIZE, NULL, 4, NULL) == pdPASS) {
                created++;
            }
        }
        if (created == 0) {
            ESP_LOGE(TAG, "Failed to create any request workers");
            return ESP_ERR_NO_MEM;
        }
        if (created < WORKER_COUNT) {
            ESP_LOGW(TAG, "Only %d of %d request workers created", created, WORKER_COUNT);
        }
        workers_started = true;
        ESP_LOGI(TAG, "%d request workers ready (free internal=%u, largest block=%u)", created,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }

    /* Create server socket */
    server_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server_socket < 0) {
        ESP_LOGE(TAG, "Socket creation failed");
        return ESP_FAIL;
    }

    int opt = 1;
    setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(server_socket, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "Bind failed");
        close(server_socket);
        return ESP_FAIL;
    }

    if (listen(server_socket, 8) < 0) {
        ESP_LOGE(TAG, "Listen failed");
        close(server_socket);
        return ESP_FAIL;
    }

    /* Non-blocking: the accept loop only calls accept() after select()
     * reports a pending connection, and must never block in it. */
    int listen_flags = fcntl(server_socket, F_GETFL, 0);
    if (listen_flags >= 0) fcntl(server_socket, F_SETFL, listen_flags | O_NONBLOCK);

    server_running = true;

    /* Start accept loop on core 1 */
    if (xTaskCreatePinnedToCore(server_task, "http_server", 5120,
                                (void *)(intptr_t)server_socket, 5,
                                &server_task_handle, 1) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start server task");
        server_running = false;
        close(server_socket);
        server_socket = -1;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Web server listening on port %d", port);
    return ESP_OK;
}

esp_err_t webserver_stop(void)
{
    server_running = false;

    /* Wait (up to ~3 s; select() wakes every 50 ms) for the accept loop to
     * exit and close the listening socket, so port 80 is free for whoever
     * binds it next. */
    for (int i = 0; i < 30 && server_task_handle; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (server_task_handle) {
        ESP_LOGW(TAG, "Server task did not stop in time");
    }
    server_socket = -1;

    return ESP_OK;
}

void webserver_set_fallback_redirect(const char *url)
{
    snprintf(fallback_redirect, sizeof(fallback_redirect), "%s", url ? url : "");
}

/* Response helper implementations */

http_response_t *response_create(int status_code, const char *content_type, const char *body)
{
    http_response_t *resp = calloc(1, sizeof(http_response_t));
    if (!resp) {
        return NULL;
    }

    resp->status_code = status_code;
    strncpy(resp->reason, status_code == 200 ? "OK" :
                          status_code == 301 ? "Moved Permanently" :
                          status_code == 302 ? "Found" :
                          status_code == 304 ? "Not Modified" :
                          status_code == 404 ? "Not Found" :
                          status_code == 500 ? "Internal Server Error" : "OK",
            sizeof(resp->reason) - 1);

    if (content_type) {
        strncpy(resp->content_type, content_type, sizeof(resp->content_type) - 1);
    } else {
        strncpy(resp->content_type, "text/html", sizeof(resp->content_type) - 1);
    }

    if (body) {
        resp->body_len = strlen(body);
        resp->body = malloc(resp->body_len + 1);
        if (resp->body) {
            memcpy(resp->body, body, resp->body_len + 1);
            resp->free_body = true;
        }
    }

    return resp;
}

http_response_t *response_create_file(const char *file_path, const char *content_type)
{
    http_response_t *resp = calloc(1, sizeof(http_response_t));
    if (!resp) {
        return NULL;
    }

    resp->status_code = 200;
    strncpy(resp->reason, "OK", sizeof(resp->reason) - 1);

    if (content_type) {
        strncpy(resp->content_type, content_type, sizeof(resp->content_type) - 1);
    } else {
        strncpy(resp->content_type, mime_type_for_path(file_path),
                sizeof(resp->content_type) - 1);
    }

    resp->file_path = strdup(file_path);
    return resp;
}

http_response_t *response_redirect(const char *location)
{
    http_response_t *resp = calloc(1, sizeof(http_response_t));
    if (!resp) {
        return NULL;
    }

    resp->status_code = 302;
    strncpy(resp->reason, "Found", sizeof(resp->reason) - 1);
    strncpy(resp->content_type, "text/html", sizeof(resp->content_type) - 1);
    resp->headers = cJSON_CreateObject();
    cJSON_AddStringToObject(resp->headers, "Location", location);
    resp->body = NULL;
    resp->body_len = 0;

    return resp;
}

void response_free(http_response_t *resp)
{
    if (!resp) {
        return;
    }

    if (resp->body && resp->free_body) {
        free(resp->body);
    }
    if (resp->file_path) {
        free(resp->file_path);
    }
    if (resp->headers) {
        cJSON_Delete(resp->headers);
    }
    free(resp);
}

void request_free(http_request_t *req)
{
    if (!req) {
        return;
    }

    if (req->headers) {
        cJSON_Delete(req->headers);
    }
    if (req->body) {
        free(req->body);
    }
    if (req->form_data) {
        cJSON_Delete(req->form_data);
    }
    if (req->files) {
        for (int i = 0; i < req->file_count; i++) {
            if (req->files[i].data) {
                free(req->files[i].data);
            }
        }
        free(req->files);
    }
    free(req);
}

http_response_t *webserver_render_response(const char *template_file, cJSON *ctx)
{
    char *html = template_render_file(template_file, ctx);
    cJSON_Delete(ctx);
    if (!html) return response_create(500, "text/plain", "Template error");
    http_response_t *res = response_create(200, "text/html", html);
    free(html);
    return res;
}

const char *request_get_form_field(http_request_t *req, const char *field_name)
{
    if (!req || !req->form_data || !field_name) {
        return NULL;
    }

    cJSON *field = cJSON_GetObjectItem(req->form_data, field_name);
    if (field && cJSON_IsString(field)) {
        return field->valuestring;
    }
    return NULL;
}

const char *request_get_form_field_last(http_request_t *req, const char *field_name)
{
    /* request_get_form_field() returns NULL when a field arrives as a JSON
     * array (multi-value submit) — e.g. a color <select> and its paired
     * <input type=color> share a field name, with the picker's value last. */
    if (!req || !req->form_data || !field_name) return NULL;
    cJSON *field = cJSON_GetObjectItem(req->form_data, field_name);
    if (!field) return NULL;
    if (cJSON_IsString(field)) return field->valuestring;
    if (cJSON_IsArray(field)) {
        int n = cJSON_GetArraySize(field);
        if (n <= 0) return NULL;
        cJSON *last = cJSON_GetArrayItem(field, n - 1);
        return (last && cJSON_IsString(last)) ? last->valuestring : NULL;
    }
    return NULL;
}

const char *request_get_query_param(http_request_t *req, const char *param_name)
{
    if (!req || !param_name || req->query_string[0] == '\0') {
        return NULL;
    }

    /* Parse query params and look up the requested one */
    cJSON *query_params = parse_query_string(req->query_string);
    if (!query_params) {
        return NULL;
    }

    cJSON *field = cJSON_GetObjectItem(query_params, param_name);
    if (field && cJSON_IsString(field)) {
        /* Merge into form_data so the value stays accessible after we free query_params */
        if (!req->form_data) {
            req->form_data = cJSON_CreateObject();
        }
        if (!cJSON_HasObjectItem(req->form_data, param_name)) {
            cJSON_AddStringToObject(req->form_data, param_name, field->valuestring);
        }
        cJSON_Delete(query_params);
        /* Return from form_data which lives as long as the request */
        cJSON *stored = cJSON_GetObjectItem(req->form_data, param_name);
        return stored ? stored->valuestring : NULL;
    }

    cJSON_Delete(query_params);
    return NULL;
}
