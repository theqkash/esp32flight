#pragma once

#include "flight_model.h"

#include "lvgl.h"

/* Full-screen route map overlay: world map with the great-circle path,
 * origin/destination markers and current aircraft position. Works without a
 * route too (position only). Call from LVGL context. */
void ui_map_open(const aircraft_t *ac, const route_info_t *rt);

/* Close the overlay if open (the screensaver does when it starts). LVGL
 * context. */
void ui_map_close(void);

/* Lazily-loaded world map image (equirectangular, 490x245), NULL if
 * missing. Placeholder for the embedded panel and the route map. */
const lv_img_dsc_t *ui_map_get_image_small(void);

/* Provided by ui.c: the screensaver lends its idle canvas to the route
 * map (NULL when it cannot: too small, in use, or a P4 board). LVGL lock
 * held. */
uint16_t *ui_amb_canvas_lend(size_t bytes);
void ui_amb_canvas_return(void);

/* Hex of the aircraft currently displayed in the full-screen route map,
 * or NULL when the overlay is closed. Call from LVGL context. */
const char *ui_map_hex(void);

/* Refresh aircraft position, altitude color, trail, and footer in-place
 * while the full-screen route map is open (preserves manual pan/zoom). */
void ui_map_update(const aircraft_t *ac, const route_info_t *rt);

/* Smoothly reposition the aircraft icon and trail tip between ADS-B polls. */
void ui_map_set_pos(double lat, double lon, float trk);
