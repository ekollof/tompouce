#ifndef CARLA_HOST_H
#define CARLA_HOST_H
#include <stddef.h>

/* Managed Carla instances for pattern-driven external plugin graphs. A project
   name is resolved under $TOMPOUCE_CARLA_ROOT or
   $XDG_CONFIG_HOME/tompouce/carla; startup and PipeWire MIDI linking run on a
   background thread so scheduler and audio work never wait for Carla. Slow
   starters keep waiting for their link instead of being killed; only a dead
   process fails the slot. */
int carla_acquire(const char *project, const char *target,
    char *error, size_t error_size);
/* Stop every owned instance and join its background thread. */
void carla_stop_all(void);
/* Stop every owned instance and release all managed slots. */
void carla_shutdown(void);
int carla_active_count(void);
int carla_ready_count(void);
/* Resolve both ends of a PipeWire link from one pw-dump document. A side
   stays -1 when it is missing or ambiguous. Returns 1 when the document
   parsed. */
int carla_pw_port_ids(const char *dump, const char *source, const char *target,
    long *source_id, long *target_id);

#endif
