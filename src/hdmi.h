/* The C790 as a source, and the demo picture that stands in for it. */
#pragma once
#include "capture.h"
#include "source.h"

struct hdmi {
	struct source s;
	struct capture cap;
};

void hdmi_init(struct hdmi *h, int preset, bool demo);
