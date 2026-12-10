#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* GET url into caller-provided buffer; NUL-terminates. Follows redirects,
 * uses the mbedTLS cert bundle for https URLs. */
esp_err_t http_get_to_buffer(const char *url, char *buf, size_t buf_size, size_t *out_len);

/* Same, with a caller-chosen timeout: enrichment lookups (routes, airline
 * names, timezones) should give up quickly instead of stalling the cycle. */
esp_err_t http_get_to_buffer_t(const char *url, char *buf, size_t buf_size, size_t *out_len,
                               int timeout_ms);

/* Same, with one extra request header (e.g. an API key). */
esp_err_t http_get_to_buffer_hdr(const char *url, char *buf, size_t buf_size, size_t *out_len,
                                 const char *hdr_key, const char *hdr_val);

/* Streaming GET for bodies too big to hold: cb gets the body in chunks as
 * they arrive and returns false to stop early (still ESP_OK). One optional
 * request header (API key). */
typedef bool (*http_chunk_cb_t)(const char *data, size_t len, void *ctx);
esp_err_t http_get_stream(const char *url, const char *hdr_key, const char *hdr_val,
                          http_chunk_cb_t cb, void *ctx, int timeout_ms);

/* POST a JSON body and read the response into buf (NUL-terminated). */
esp_err_t http_post_to_buffer(const char *url, const char *body,
                              char *buf, size_t buf_size);

/* Same, with a caller-chosen timeout (enrichment gives up fast). */
esp_err_t http_post_to_buffer_t(const char *url, const char *body,
                                char *buf, size_t buf_size, int timeout_ms);

/* POST a small text body (used for ntfy notifications). */
esp_err_t http_post_text(const char *url, const char *body,
                         const char *hdr_key, const char *hdr_val);

/* Persistent keep-alive GET: one cached connection per slot, reused across
 * calls to the same host (the 8 s flight cycle). Single-task use per slot.
 * On any error the cached client is dropped and rebuilt next call. */
#define HTTP_KEEPALIVE_SLOTS 5   /* 0-2 aggregators, 3 adsbdb(+airlines), 4 hexdb */
/* Keep-alive GET with a caller-chosen timeout (enrichment gives up fast). */
esp_err_t http_get_keepalive_t(int slot, const char *url,
                               char *buf, size_t buf_size, size_t *out_len,
                               int timeout_ms);

/* Extra request header sent on every call of a keep-alive slot (API keys);
 * value NULL or empty removes it. The strings must stay valid. */
void http_keepalive_set_header(int slot, const char *key, const char *val);

esp_err_t http_get_keepalive(int slot, const char *url,
                             char *buf, size_t buf_size, size_t *out_len);
