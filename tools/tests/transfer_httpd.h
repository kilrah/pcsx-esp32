/* esp_http_server.h for transfer_test.c: a request holds its headers, its
   body and the answer; transfer_test.c implements the calls. */
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "esp_err.h"

typedef void *httpd_handle_t;
typedef enum
{
    HTTP_GET,
    HTTP_PUT,
    HTTP_DELETE,
    HTTP_MOVE
} httpd_method_t;

typedef struct httpd_req
{
    const char *uri;
    size_t content_len;
    /* Request headers and query, or NULL */
    const char *marker, *destination, *query;
    /* The body; recv answers a timeout first when timeouts is set, and an
       error once fail_at bytes were read when it is not 0 */
    const char *body;
    size_t body_at, fail_at;
    int timeouts;
    /* The answer */
    int status;
    char type[48];
    char out[16384];
    size_t out_length;
    bool ended;
} httpd_req_t;

typedef struct
{
    const char *uri;
    httpd_method_t method;
    esp_err_t (*handler)(httpd_req_t *request);
} httpd_uri_t;

typedef esp_err_t (*httpd_open_func_t)(httpd_handle_t server, int fd);
typedef void (*httpd_close_func_t)(httpd_handle_t server, int fd);
typedef bool (*httpd_uri_match_func_t)(const char *reference, const char *uri, size_t length);

typedef struct
{
    size_t stack_size;
    unsigned task_caps;
    unsigned max_open_sockets;
    httpd_open_func_t open_fn;
    httpd_close_func_t close_fn;
    httpd_uri_match_func_t uri_match_fn;
    bool lru_purge_enable;
} httpd_config_t;

#define HTTPD_DEFAULT_CONFIG() {0}
#define HTTPD_SOCK_ERR_TIMEOUT -3

typedef enum
{
    HTTPD_400_BAD_REQUEST = 400,
    HTTPD_403_FORBIDDEN = 403,
    HTTPD_404_NOT_FOUND = 404,
    HTTPD_500_INTERNAL_SERVER_ERROR = 500
} httpd_err_code_t;

bool httpd_uri_match_wildcard(const char *reference, const char *uri, size_t length);
esp_err_t httpd_start(httpd_handle_t *server, const httpd_config_t *config);
esp_err_t httpd_stop(httpd_handle_t server);
esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *uri);
esp_err_t httpd_resp_set_type(httpd_req_t *request, const char *type);
esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status);
esp_err_t httpd_resp_send(httpd_req_t *request, const char *data, ssize_t length);
esp_err_t httpd_resp_send_chunk(httpd_req_t *request, const char *data, ssize_t length);
esp_err_t httpd_resp_sendstr(httpd_req_t *request, const char *text);
esp_err_t httpd_resp_send_err(httpd_req_t *request, httpd_err_code_t code, const char *text);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *request, const char *field, char *value,
        size_t size);
esp_err_t httpd_req_get_url_query_str(httpd_req_t *request, char *query, size_t size);
esp_err_t httpd_query_key_value(const char *query, const char *key, char *value, size_t size);
int httpd_req_recv(httpd_req_t *request, char *data, size_t size);
