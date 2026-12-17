// Host-side check: the public header alone must compile as C++20.
#include "xmatch/matching_engine_api.hpp"

static_assert(__cplusplus == 202002L, "this target must build as C++20");
static_assert(xmatch::kApiVersion >= 1);
