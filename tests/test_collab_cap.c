/* Collab capability gates (docs/multiplayer.md section 13.2). An all-local
   composite passes; one remote body gates every slot until the room brings
   a consent allowlist. A test hook forces the remote path open. */
#include "collab.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void) {
    /* With no remote body the whole composite is local code: every slot
       passes, every capability, any target. */
    assert(collab_capability_allowed(0,COLLAB_CAP_OSC,NULL));
    assert(collab_capability_allowed(1,COLLAB_CAP_OSC,"127.0.0.1:57120"));
    assert(collab_capability_allowed(15,COLLAB_CAP_MIDI_OUT,NULL));
    assert(collab_capability_allowed(7,COLLAB_CAP_LV2,NULL));
    assert(collab_capability_allowed(3,COLLAB_CAP_SAMPLES,NULL));
    assert(collab_capability_allowed(2,COLLAB_CAP_CSOUND,NULL));
    assert(collab_capability_allowed(9,COLLAB_CAP_HYDRA,NULL));
    /* Unknown capabilities never pass. */
    assert(!collab_capability_allowed(3,(CollabCap)99,NULL));
    /* One remote body arms the composite-wide gate: every slot, including
       slot 0, denies by default. */
    assert(collab_room_set_slot(1,"REMOTE1",7,1));
    assert(!collab_capability_allowed(0,COLLAB_CAP_OSC,NULL));
    assert(!collab_capability_allowed(1,COLLAB_CAP_OSC,NULL));
    assert(!collab_capability_allowed(15,COLLAB_CAP_MIDI_OUT,"hw:1,0"));
    assert(!collab_capability_allowed(1,COLLAB_CAP_LV2,"urn:example:synth"));
    assert(!collab_capability_allowed(1,COLLAB_CAP_LV2,"patch.carxp"));
    assert(!collab_capability_allowed(0,COLLAB_CAP_SAMPLES,"example.com"));
    assert(!collab_capability_allowed(1,COLLAB_CAP_CSOUND,"csound"));
    assert(!collab_capability_allowed(1,COLLAB_CAP_HYDRA,"render"));
    assert(!collab_capability_allowed(65535,COLLAB_CAP_OSC,NULL));
    assert(!collab_capability_allowed(3,(CollabCap)99,NULL));
    /* Test hook opens the remote path; clearing it restores the default. */
    collab_capability_set_test(1);
    assert(collab_capability_allowed(1,COLLAB_CAP_OSC,NULL));
    assert(collab_capability_allowed(7,COLLAB_CAP_MIDI_OUT,NULL));
    assert(collab_capability_allowed(0,COLLAB_CAP_LV2,"urn:example:synth"));
    assert(collab_capability_allowed(1,COLLAB_CAP_SAMPLES,"example.com"));
    assert(collab_capability_allowed(1,COLLAB_CAP_CSOUND,"csound"));
    assert(collab_capability_allowed(1,COLLAB_CAP_HYDRA,"render"));
    collab_capability_set_test(0);
    assert(!collab_capability_allowed(1,COLLAB_CAP_OSC,NULL));
    assert(!collab_capability_allowed(0,COLLAB_CAP_LV2,"urn:example:synth"));
    assert(!collab_capability_allowed(1,COLLAB_CAP_SAMPLES,"example.com"));
    assert(!collab_capability_allowed(1,COLLAB_CAP_CSOUND,"csound"));
    assert(!collab_capability_allowed(1,COLLAB_CAP_HYDRA,"render"));
    /* Removing the last remote body returns the composite to local. */
    collab_room_reset();
    assert(collab_capability_allowed(0,COLLAB_CAP_OSC,NULL));
    assert(collab_capability_allowed(1,COLLAB_CAP_OSC,NULL));
    {
        char host[254], long_host[256];
        assert(collab_samples_host("Example.COM",host,sizeof(host)));
        assert(!strcmp(host,"example.com"));
        assert(collab_samples_host("raw.githubusercontent.com",host,sizeof(host)));
        assert(!strcmp(host,"raw.githubusercontent.com"));
        assert(!collab_samples_host("example.com",host,4));
        assert(!collab_samples_host("",host,sizeof(host)));
        assert(!collab_samples_host("*.example.com",host,sizeof(host)));
        assert(!collab_samples_host(".example.com",host,sizeof(host)));
        assert(!collab_samples_host("example.com.",host,sizeof(host)));
        assert(!collab_samples_host("-example.com",host,sizeof(host)));
        assert(!collab_samples_host("example.com-",host,sizeof(host)));
        assert(!collab_samples_host("ex..ample.com",host,sizeof(host)));
        assert(!collab_samples_host("example.com:443",host,sizeof(host)));
        assert(!collab_samples_host("example.com/x",host,sizeof(host)));
        assert(!collab_samples_host("user@example.com",host,sizeof(host)));
        memset(long_host,'a',253);
        long_host[253]=0;
        assert(collab_samples_host(long_host,host,sizeof(host)));
        memset(long_host,'a',254);
        long_host[254]=0;
        assert(!collab_samples_host(long_host,host,sizeof(host)));
    }
    puts("collab capabilities ok");
    return 0;
}
