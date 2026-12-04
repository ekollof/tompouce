#ifndef DIRECTOR_CENSUS_H
#define DIRECTOR_CENSUS_H
#include <stdint.h>
/* Live per-room census as a JSON object: {"rooms":[...]}. Never includes
   keys, tokens, sealed blobs, profiles or addresses. Caller frees. */
char *director_census_json(uint64_t now_us);
#endif
