// What the computer is playing, as the heights of a visualiser's bars: listens to the sound output
// through PipeWire while one of these exists, and to nothing when none does. The microphone isn't
// involved, and nothing is kept.
#pragma once

#include <glib.h>

#define SPECTRUM_MAX 64

typedef struct Spectrum Spectrum;

Spectrum *spectrum_new(void); // NULL: no PipeWire
void spectrum_free(Spectrum *s);
// The bars as they are now, low notes first, 0..1 each. Call it once for every frame: the bars rise at
// once and fall slowly, by how long it has been. FALSE: all of them are down (silence).
gboolean spectrum_read(Spectrum *s, float *bars, int n);
