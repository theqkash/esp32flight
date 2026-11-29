#include "trails.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

#define TRAIL_SLOTS 96

typedef struct {
    char     hex[7];
    uint8_t  n;
    uint8_t  head;
    uint32_t last_cycle;
    float    lat[TRAIL_LEN];
    float    lon[TRAIL_LEN];
} trail_t;

/* Allocated in PSRAM on ESP32 so 15-min trails (~90 KB) don't touch internal RAM. */
static trail_t *s_trails;
static uint32_t s_cycle;

static bool trails_ready(void)
{
    if (s_trails == NULL) {
#ifdef ESP_PLATFORM
        s_trails = heap_caps_calloc(TRAIL_SLOTS, sizeof(trail_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_trails == NULL) {
            s_trails = calloc(TRAIL_SLOTS, sizeof(trail_t));
        }
#else
        s_trails = calloc(TRAIL_SLOTS, sizeof(trail_t));
#endif
    }
    return s_trails != NULL;
}

static trail_t *slot_for(const char *hex)
{
    trail_t *oldest = &s_trails[0];
    for (int i = 0; i < TRAIL_SLOTS; i++) {
        if (s_trails[i].hex[0] != '\0' && strcmp(s_trails[i].hex, hex) == 0) {
            return &s_trails[i];
        }
        if (s_trails[i].last_cycle < oldest->last_cycle) {
            oldest = &s_trails[i];
        }
    }
    memset(oldest, 0, sizeof(*oldest));
    strlcpy(oldest->hex, hex, sizeof(oldest->hex));
    return oldest;
}

void trails_update(const aircraft_list_t *list)
{
    if (!trails_ready()) {
        return;
    }
    s_cycle++;
    for (int i = 0; i < list->count; i++) {
        const aircraft_t *ac = &list->ac[i];
        if (!ac->has_pos || ac->hex[0] == '\0') {
            continue;
        }
        trail_t *t = slot_for(ac->hex);
        t->last_cycle = s_cycle;
        /* skip duplicates when the position did not change */
        if (t->n > 0) {
            int last = (t->head + TRAIL_LEN - 1) % TRAIL_LEN;
            if (t->lat[last] == (float)ac->lat && t->lon[last] == (float)ac->lon) {
                continue;
            }
        }
        t->lat[t->head] = (float)ac->lat;
        t->lon[t->head] = (float)ac->lon;
        t->head = (t->head + 1) % TRAIL_LEN;
        if (t->n < TRAIL_LEN) {
            t->n++;
        }
    }
}

int trails_get(const char *hex, float *lat, float *lon, int max)
{
    if (s_trails == NULL) {
        return 0;
    }
    for (int i = 0; i < TRAIL_SLOTS; i++) {
        if (s_trails[i].hex[0] != '\0' && strcmp(s_trails[i].hex, hex) == 0) {
            const trail_t *t = &s_trails[i];
            int n = t->n < max ? t->n : max;
            int start = (t->head + TRAIL_LEN - t->n) % TRAIL_LEN;
            for (int k = 0; k < n; k++) {
                int idx = (start + (t->n - n) + k) % TRAIL_LEN;
                lat[k] = t->lat[idx];
                lon[k] = t->lon[idx];
            }
            return n;
        }
    }
    return 0;
}
