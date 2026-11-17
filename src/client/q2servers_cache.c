#include "client.h"
#include "q2servers_cache.h"
#include "common/files.h"
#include <time.h>
#if USE_CURL
#include <curl/curl.h>
static CURLM *multi;
static CURL *easy;
#endif
#define CACHE_FILE "q2pro-x/cache/q2servers.json"
#define CACHE_TEMP "q2pro-x/cache/q2servers.json.tmp"
static q2sc_address_t saved[Q2SC_MAX], result[Q2SC_MAX];
static unsigned char response[Q2SC_MAX * 6];
static size_t response_size;
static int saved_count;
static bool pending, from_cache;

bool Q2SC_Source(const char *url)
{
    return !strcmp(url, "http://q2servers.com/?raw=2") || !strcmp(url, "https://q2servers.com/?raw=2");
}
bool Q2SC_Pending(void) { return pending; }
bool Q2SC_UsingCache(void) { return from_cache; }
void Q2SC_Cancel(void)
{
#if USE_CURL
    if (multi && easy) curl_multi_remove_handle(multi, easy);
    if (easy) curl_easy_cleanup(easy);
    if (multi) curl_multi_cleanup(multi);
    easy = NULL; multi = NULL;
#endif
    pending = false;
}
static void load_cache(void)
{
    qhandle_t f; saved_count = 0;
    int64_t len = FS_OpenFile(CACHE_FILE, &f, FS_MODE_READ | FS_TYPE_REAL | FS_PATH_BASE);
    if (len < 0) return;
    if (len > 0 && len <= 49152) {
        char *text = Z_Malloc(len + 1); text[len] = 0;
        if (FS_Read(text, len, f) != len || !Q2SC_JSON(text, len, saved, &saved_count)) saved_count = 0;
        Z_Free(text);
    }
    FS_CloseFile(f);
}
static void save_cache(int count)
{
    if (Cvar_VariableInteger("q2prox_config_readonly")) return;
    char *text = Z_Malloc(49152); int len = Q_snprintf(text, 49152,
        "{\"version\":1,\"source\":\"q2servers.com\",\"saved\":%lld,\"servers\":[", (long long)time(NULL));
    for (int i = 0; i < count; i++) {
        const q2sc_address_t *a = &result[i];
        len += Q_snprintf(text + len, 49152 - len, "%s\"%u.%u.%u.%u:%u\"", i ? "," : "",
            a->ip[0],a->ip[1],a->ip[2],a->ip[3],a->port);
    }
    len += Q_snprintf(text + len, 49152 - len, "]}\n");
    qhandle_t f;
    if (FS_OpenFile(CACHE_TEMP, &f, FS_MODE_WRITE | FS_PATH_BASE) >= 0) {
        bool ok = FS_Write(text, len, f) == len;
        if (FS_CloseFile(f) < 0) ok = false;
        if (ok && FS_ReplaceFileEx(CACHE_TEMP, CACHE_FILE, FS_PATH_BASE) < 0)
            Com_DPrintf("q2servers: cannot replace cache; previous list preserved\n");
    }
    Z_Free(text);
}
#if USE_CURL
static size_t receive(char *data, size_t size, size_t n, void *unused)
{
    (void)unused;
    if (size && n > (sizeof(response) - response_size) / size) return 0;
    size *= n;
    memcpy(response + response_size, data, size); response_size += size;
    return size;
}
#endif
void Q2SC_Start(const char *url)
{
    Q2SC_Cancel(); load_cache(); response_size = 0; from_cache = false; pending = true;
#if USE_CURL
    multi = curl_multi_init(); easy = curl_easy_init();
    if (!multi || !easy) return;
    cvar_t *timeout = Cvar_Get("cl_serverbrowser_master_timeout", "4", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    long seconds = saved_count ? Q_clip(timeout->integer, 1, 60) : Q_clip(Cvar_VariableInteger("cl_http_blocking_timeout"), 4, 60);
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, seconds);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, seconds);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, com_version->string);
    curl_easy_setopt(easy, CURLOPT_FAILONERROR, 1L);
    const char *proxy = Cvar_VariableString("cl_http_proxy");
    curl_easy_setopt(easy, CURLOPT_PROXY, *proxy ? proxy : NULL);
    if (Cvar_VariableInteger("cl_http_insecure")) {
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    if (curl_multi_add_handle(multi, easy) != CURLM_OK) {
        curl_easy_cleanup(easy); easy = NULL;
    }
#endif
}
int Q2SC_Poll(const q2sc_address_t **addresses)
{
    if (!pending) return 0;
    int count = 0;
#if USE_CURL
    if (multi && easy) {
        int running = 0;
        CURLMcode code = curl_multi_perform(multi, &running);
        if (code == CURLM_OK && running) return -1;
        int messages; CURLMsg *msg;
        while ((msg = curl_multi_info_read(multi, &messages))) {
            long status = 0; char *type = NULL;
            curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
            curl_easy_getinfo(easy, CURLINFO_CONTENT_TYPE, &type);
            if (msg->msg == CURLMSG_DONE && msg->data.result == CURLE_OK && status >= 200 && status < 300 &&
                !(type && (strstr(type, "html") || strstr(type, "json"))) &&
                Q2SC_Binary(response, response_size, result, &count)) save_cache(count);
            else count = 0;
        }
    }
#endif
    Q2SC_Cancel();
    if (!count && saved_count) {
        memcpy(result, saved, saved_count * sizeof(*result)); count = saved_count; from_cache = true;
    }
    *addresses = result;
    return count;
}
