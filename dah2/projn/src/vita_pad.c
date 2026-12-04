/* Padding at the end of the read-only segment.
 *
 * vita-elf-create appends ~3.3 KB of module data after the last byte of the
 * text/rodata segment, and fails ("segment 1 overlaps") when the linker put
 * the data segment closer than that. The gap is whatever the code size leaves
 * before the next 4 KB boundary, so any change can trigger it; this array
 * moves the end of the segment. vita_pad.h holds the size: fit_pad.py picks
 * it after a link. */
#include "vita_pad.h"
__attribute__((used, aligned(4))) const unsigned char dah2_segment_pad[DAH2_PAD_BYTES] = { 1 };
