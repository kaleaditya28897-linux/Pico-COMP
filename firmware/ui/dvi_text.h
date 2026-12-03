/* 640x480@60 DVI over HSTX (GPIO12-19), text only: 80 x 30 cells of 8x16 glyphs, rendered scanline by
 * scanline from the core's cell buffer (term_cells()) inside the DMA interrupt, so there is no frame
 * buffer. Needs clk_sys = 126 MHz (25.2 MHz pixel clock). */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "comp/term.h"

typedef enum { DVI_SCHEME_AMBER, DVI_SCHEME_GREEN, DVI_SCHEME_PAPER } dvi_scheme_t;

void dvi_init(const cell_t *cells, int rows, dvi_scheme_t scheme);
void dvi_set_scheme(dvi_scheme_t scheme);
void dvi_set_cursor(int x, int y);          /* blinking underline; (-1, -1) hides it */
void dvi_enable(bool on);                   /* off: no signal (standby), HSTX and DMA stopped */
