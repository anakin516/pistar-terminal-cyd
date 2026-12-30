#include "flags.h"

const uint16_t* flag_pixels(const char* key) {
  const FlagEntry* f = flag_find(key);
  return f ? f->pixels : nullptr;
}
