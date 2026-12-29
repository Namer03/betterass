#pragma once

#include "lib.h"

const struct ba_index *ba_index_of(ASS_Track *t);
int ba_index_started(const struct ba_index *x, const ASS_Track *t, long long now);
void ba_index_free(struct ba_index *x);
void ba_motion_free(struct ba_motion *m);
