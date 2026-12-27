#pragma once
#include "app/history.h"

class QIODevice;

// Writes samples [begin, end) as CSV: time_s, then one column per variable. Values are
// written so that they read back exactly; missing ones are left empty. Returns false on
// a write error, which `out` then describes.
bool writeCsv(const History &history, uint64_t begin, uint64_t end, QIODevice &out);
