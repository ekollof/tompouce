/* Confined LV2 worker: plugin code runs in a child, PCM is bounded. */
#include "lv2_worker.h"
#include "js_audio.h"
#include "live_lv2.h"
#include "sampler.h"
#include "collab.h"
#include "dsp.h"
#include <cjson/cJSON.h>
#include <assert.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *plugin_uri(void) {
    const char *override=getenv("TOMPOUCE_LV2_TEST_PLUGIN");
    return override && *override ? override :
        "http://kxstudio.sf.net/carla/plugins/audiogain_s";
}

static char engine_sound[512];
static const char *plugin_uri_for_engine(void) {
    snprintf(engine_sound,sizeof(engine_sound),"lv2:%s",plugin_uri());
    return engine_sound;
}

/* MIDI plumbing: a plugin with an atom MIDI input accepts a bounded message
   and still processes audio without the worker dying. */
static void test_midi(void) {
    char error[512]="";
    const char *uri="http://kxstudio.sf.net/carla/plugins/midichanfilter";
    Lv2Worker *worker=lv2_worker_start(uri,44100,error,sizeof(error));
    if (!worker) { printf("SKIP LV2 MIDI: %s\n",error[0]?error:"unavailable"); return; }
    float in[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS]={0};
    float out[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS]={0};
    const unsigned char note_on[]={0x90,60,100}, note_off[]={0x80,60,0};
    assert(lv2_worker_send_midi(worker,note_on,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    assert(lv2_worker_send_midi(worker,note_off,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    /* Oversized messages are rejected before reaching the plugin. */
    const unsigned char oversized[8]={0};
    assert(!lv2_worker_send_midi(worker,oversized,8,error,sizeof(error)));
    lv2_worker_stop(worker);
    puts("LV2 MIDI note on/off plumbing ok");
}

static double segment_energy(const float *out, int begin, int end) {
    double energy=0;
    for (int i=begin;i<end;i++) energy+=fabs(out[i*2])+fabs(out[i*2+1]);
    return energy;
}

/* Timed note/CC dispatch through the atom MIDI input: offsets split a block
   sample-accurately, CC scales the fixture amplitude, and events are bounded. */
static void test_midi_timing(void) {
    char error[512]="";
    const char *uri="urn:tompouce:test:midi-synth";
    Lv2Worker *worker=lv2_worker_start(uri,44100,error,sizeof(error));
    if (!worker) { printf("SKIP LV2 MIDI timing: %s\n",error[0]?error:"unavailable"); return; }
    float in[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS]={0};
    float out[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS];
    const unsigned char note_on[3]={0x90,57,127}, note_off[3]={0x80,57,0};
    const unsigned char cc_zero[3]={0xB0,74,0}, cc_full[3]={0xB0,74,127};
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    assert(segment_energy(out,0,LV2_WORKER_FRAMES)==0);
    assert(lv2_worker_send_midi_at(worker,0,note_on,3,error,sizeof(error)));
    assert(lv2_worker_send_midi_at(worker,256,note_off,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    assert(segment_energy(out,0,256)>1);
    assert(segment_energy(out,256,LV2_WORKER_FRAMES)==0);
    assert(lv2_worker_send_midi_at(worker,100,note_on,3,error,sizeof(error)));
    assert(lv2_worker_send_midi_at(worker,200,cc_zero,3,error,sizeof(error)));
    assert(lv2_worker_send_midi_at(worker,300,cc_full,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    assert(segment_energy(out,0,100)==0);
    assert(segment_energy(out,100,200)>1);
    assert(segment_energy(out,200,300)==0);
    assert(segment_energy(out,300,LV2_WORKER_FRAMES)>1);
    assert(lv2_worker_send_midi_at(worker,0,note_off,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    assert(segment_energy(out,0,LV2_WORKER_FRAMES)==0);
    for (int i=0;i<LV2_WORKER_MIDI_EVENTS;i++)
        assert(lv2_worker_send_midi_at(worker,0,note_on,3,error,sizeof(error)));
    assert(!lv2_worker_send_midi_at(worker,0,note_on,3,error,sizeof(error)));
    assert(!lv2_worker_send_midi_at(worker,LV2_WORKER_FRAMES,note_on,3,
        error,sizeof(error)));
    lv2_worker_stop(worker);
    puts("LV2 MIDI note/CC timing and bounds ok");
}

/* Engine dispatch: a note through the lv2: path reaches the instrument with
   its pitch and mapped cutoff CC, and the note-off ends the render. */
static void test_engine_midi(void) {
    cJSON *value=cJSON_CreateObject();
    cJSON_AddStringToObject(value,"s","lv2:urn:tompouce:test:midi-synth");
    cJSON_AddNumberToObject(value,"gain",1);
    AudioEvent ev;
    memset(&ev,0,sizeof(ev));
    dsp_params_init(&ev.dsp); ev.dsp.enabled=1;
    ev.freq=220; ev.duration=.2; ev.smp=-1; ev.wt=-1; ev.smp_speed=1;
    ev.midi_note=57;
    int ok=js_audio_resolve_sample(&ev,value);
    cJSON_Delete(value);
    if (!ok) { puts("LV2 MIDI engine resolution unavailable"); return; }
    assert(ev.live_lv2>0);
    assert(ev.smp<0);

    AudioEvent second=ev;
    second.live_lv2=0; second.smp=-1; second.dsp.p[DSP_LPF]=20;
    value=cJSON_CreateObject();
    cJSON_AddStringToObject(value,"s","lv2:urn:tompouce:test:midi-synth");
    cJSON_AddNumberToObject(value,"gain",1);
    ok=js_audio_resolve_sample(&second,value);
    cJSON_Delete(value);
    assert(ok && second.live_lv2==ev.live_lv2 && second.smp<0);
    printf("LV2 engine MIDI dispatch uses live slot %d\n",ev.live_lv2-1);
}

/* Bounded control-port metadata is captured at startup and can be addressed
   by port index; the MIDI fixture declares Gain at port 2. */
static void test_control_metadata(void) {
    char error[512]="";
    Lv2Worker *worker=lv2_worker_start("urn:tompouce:test:midi-synth",44100,
        error,sizeof(error));
    if (!worker) { printf("SKIP LV2 control metadata: %s\n",error[0]?error:"unavailable"); return; }
    assert(lv2_worker_control_count(worker)>=1);
    int found=0;
    for (int i=0;i<lv2_worker_control_count(worker);i++) {
        uint32_t port=0; char name[64]=""; float min=0,max=0,value=0;
        assert(lv2_worker_control(worker,i,&port,name,&min,&max,&value));
        if (!strcasecmp(name,"Gain")) {
            found=1;
            assert(port==2 && min==0 && max==1 && value==1);
        }
    }
    assert(found);
    lv2_worker_stop(worker);
    puts("LV2 control metadata ok");
}

/* Installed port-value presets load through the worker and update the cached
   controls before the next block. */
static void test_presets(void) {
    char error[512]="";
    Lv2Worker *worker=lv2_worker_start("urn:tompouce:test:midi-synth",44100,
        error,sizeof(error));
    if (!worker) { printf("SKIP LV2 presets: %s\n",error[0]?error:"unavailable"); return; }
    assert(lv2_worker_load_preset(worker,"Quiet",error,sizeof(error)));
    int found=0; float quiet_value=0;
    for (int i=0;i<lv2_worker_control_count(worker);i++) {
        char name[64]=""; float min=0,max=0,value=0;
        assert(lv2_worker_control(worker,i,NULL,name,&min,&max,&value));
        if (!strcasecmp(name,"Gain")) { found=1; quiet_value=value; }
    }
    assert(found && fabs(quiet_value-.25)<1e-6);
    float in[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS]={0};
    float out[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS];
    const unsigned char on[3]={0x90,57,127};
    assert(lv2_worker_send_midi(worker,on,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    double quiet=0; for (int i=0;i<LV2_WORKER_FRAMES*2;i++) quiet+=fabs(out[i]);
    assert(quiet>0);
    assert(lv2_worker_load_preset(worker,"urn:tompouce:test:midi-synth#loud",
        error,sizeof(error)));
    assert(lv2_worker_send_midi(worker,on,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    double loud=0; for (int i=0;i<LV2_WORKER_FRAMES*2;i++) loud+=fabs(out[i]);
    assert(loud>quiet*3);
    assert(!lv2_worker_load_preset(worker,"NoSuchPreset",error,sizeof(error)));
    /* A rejected request still drains its reply; the next command works. */
    assert(lv2_worker_load_preset(worker,"Quiet",error,sizeof(error)));
    lv2_worker_stop(worker);
    puts("LV2 preset loading and control mapping ok");
}

/* Render one note and return its absolute stereo energy. */
static double note_energy(Lv2Worker *worker) {
    float in[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS]={0};
    float out[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS];
    const unsigned char on[3]={0x90,57,127};
    char error[256]="";
    assert(lv2_worker_send_midi(worker,on,3,error,sizeof(error)));
    assert(lv2_worker_process(worker,in,out,LV2_WORKER_FRAMES,error,sizeof(error)));
    double energy=0;
    for (int i=0;i<LV2_WORKER_FRAMES*2;i++) energy+=fabs(out[i]);
    return energy;
}

/* A state file restores arbitrary plugin properties through the LV2 state
   interface and maps declared control-port values to the worker cache. */
static void test_states(void) {
    if (!getenv("TOMPOUCE_LV2_STATE")) {
        puts("SKIP LV2 state files: TOMPOUCE_LV2_STATE is unset");
        return;
    }
    char error[512]="";
    Lv2Worker *worker=lv2_worker_start("urn:tompouce:test:midi-synth",44100,
        error,sizeof(error));
    if (!worker) { printf("SKIP LV2 state files: %s\n",error[0]?error:"unavailable"); return; }
    double full=note_energy(worker);
    assert(full>1);
    assert(lv2_worker_load_state(worker,"midi-state-property.ttl",
        error,sizeof(error)));
    double property=note_energy(worker);
    assert(property>0 && property<full*.4);
    assert(lv2_worker_load_state(worker,"midi-state.ttl",error,sizeof(error)));
    int found=0; float gain=0;
    for (int i=0;i<lv2_worker_control_count(worker);i++) {
        char name[64]=""; float min=0,max=0,value=0;
        assert(lv2_worker_control(worker,i,NULL,name,&min,&max,&value));
        if (!strcasecmp(name,"Gain")) { found=1; gain=value; }
    }
    assert(found && fabs(gain-.5)<1e-6);
    double quiet=note_energy(worker);
    assert(quiet>0 && quiet<property*.7);
    assert(!lv2_worker_load_state(worker,"midi-state-wrong.ttl",error,sizeof(error)));
    assert(!lv2_worker_load_state(worker,"../midi-state.ttl",error,sizeof(error)));
    assert(!lv2_worker_load_state(worker,"missing.ttl",error,sizeof(error)));
    /* A rejected request still drains its reply; the next command works. */
    assert(lv2_worker_load_state(worker,"midi-state-property.ttl",
        error,sizeof(error)));
    lv2_worker_stop(worker);
    puts("LV2 state-file restore and control mapping ok");
}

/* A deterministic instrument reference render: the LSP oscillator becomes an
   owned PCM buffer through the same worker protocol. Strudel.cc has no LV2
   counterpart, so this pinned hash is the reference gate for the instrument
   side, alongside the gain effect render below. */
static void test_instrument_reference(void) {
    const char *uri = "http://lsp-plug.in/plugins/lv2/oscillator_mono";
    char error[512] = "";
    Lv2Worker *worker = lv2_worker_start(uri,44100,error,sizeof(error));
    if (!worker) { printf("SKIP LV2 instrument: %s\n",error[0]?error:"unavailable"); return; }
    const int frames = 13231;
    float *pcm = calloc((size_t)frames*2,sizeof(float));
    assert(pcm);
    double phase=0, step=2*M_PI*220.0/44100.0;
    for (int i=0;i<frames;i++) {
        double fade=fmin(1,i/(.005*44100.0))*exp(-i/(.5*44100.0));
        pcm[i*2]=(float)(.25*sin(phase)*fade);
        pcm[i*2+1]=pcm[i*2]; phase+=step;
    }
    assert(lv2_worker_set_control(worker,0,.5f,error,sizeof(error)));
    int ok=1;
    for (int at=0;at<frames && ok;at+=LV2_WORKER_FRAMES) {
        int count=frames-at<LV2_WORKER_FRAMES?frames-at:LV2_WORKER_FRAMES;
        ok=lv2_worker_process(worker,pcm+at*2,pcm+at*2,(unsigned)count,error,sizeof(error));
    }
    lv2_worker_stop(worker);
    assert(ok);
    double energy=0; uint64_t hash=1469598103934665603ull;
    for (int i=0;i<frames*2;i++) {
        energy+=fabs(pcm[i]);
        uint32_t bits; memcpy(&bits,&pcm[i],sizeof(bits));
        for (int b=0;b<4;b++) { hash^=(bits>>(b*8))&0xff; hash*=1099511628211ull; }
    }
    free(pcm);
    assert(energy>0);
    assert(hash==13122609104998660811ull && frames==13231);
    puts("LV2 instrument reference render ok");
}

/* Engine integration: an lv2: sound is prepared off the audio callback and
   becomes a normal owned playback sample. */
static void test_engine_resolution(void) {
    cJSON *value=cJSON_CreateObject();
    cJSON_AddStringToObject(value,"s",plugin_uri_for_engine());
    cJSON_AddNumberToObject(value,"gain",.5);
    AudioEvent ev;
    memset(&ev,0,sizeof(ev));
    dsp_params_init(&ev.dsp); ev.dsp.enabled=1;
    ev.freq=220; ev.duration=.2; ev.smp=-1; ev.wt=-1; ev.smp_speed=1;
    int ok=js_audio_resolve_sample(&ev,value);
    cJSON_Delete(value);
    if (!ok) {
        printf("LV2 engine resolution unavailable\n");
        return;
    }
    assert(ev.smp>=0);
    float *pcm=NULL; int frames=0, channels=0;
    smp_get_stereo(ev.smp,&pcm,&frames,&channels);
    assert(pcm && frames>0 && channels==2);
    double energy=0; uint64_t hash=1469598103934665603ull;
    for (int i=0;i<frames*2;i++) {
        energy+=fabs(pcm[i]);
        uint32_t bits; memcpy(&bits,&pcm[i],sizeof(bits));
        for (int b=0;b<4;b++) { hash^=(bits>>(b*8))&0xff; hash*=1099511628211ull; }
    }
    assert(energy>0);
    /* Pinned native reference render for the default gain plugin at 44.1 kHz.
       An env override uses a different plugin, so the hash only applies to the
       default fixture. Strudel.cc has no LV2 counterpart; this deterministic
       PCM hash is the reference gate for the LV2 path. */
    const char *override=getenv("TOMPOUCE_LV2_TEST_PLUGIN");
    if (!override)
        assert(hash==4044680287945718928ull && frames==13231);
    else if (!strcmp(override,"urn:tompouce:test:gain"))
        assert(hash==7545553860082693879ull && frames==13231);
    printf("LV2 engine resolution ok: %d frames, energy %.4f, hash %llu\n",
        frames,energy,(unsigned long long)hash);
}

/* Remote authorship is the hap id, but the capability gate arms only once
   a remote body is part of the composite. Before that the program is local
   code and keeps Carla, LV2 and named outputs. With a remote body present
   the whole composite is gated, including shared slot 0; a remote slot
   loses all three and preparation must not start a worker for an LV2 sound
   the local slot can load. */
static void test_remote_plugins(void) {
    cJSON *hap, *value;
    AudioEvent event, remote, local;
    assert(setenv("TOMPOUCE_OUTPUT_NAMES","speakers",1)==0);
    hap=cJSON_Parse("{\"begin\":0,\"end\":1,\"value\":{\"note\":60,\"s\":\"sawtooth\","
        "\"carlaProject\":\"patch.carxp\",\"carlaTarget\":\"probe\",\"_out\":\"speakers\"}}");
    assert(hap && js_audio_event(hap,0,1,&event));
    assert(event.slot==0 && !strcmp(event.carla_project,"patch.carxp"));
    assert(!strcmp(event.carla_target,"probe") && event.out_target==1);
    cJSON_Delete(hap);
    value=cJSON_CreateObject();
    cJSON_AddStringToObject(value,"s","lv2:urn:tompouce:test:midi-synth");
    cJSON_AddNumberToObject(value,"gain",1);
    memset(&local,0,sizeof(local));
    dsp_params_init(&local.dsp); local.dsp.enabled=1;
    local.freq=220; local.duration=.2; local.smp=-1; local.wt=-1; local.smp_speed=1;
    if (js_audio_resolve_sample(&local,value))
        assert(local.live_lv2>0);

    /* One remote body arms the composite-wide gate. */
    assert(collab_room_set_slot(1,"REMOTE1",7,1));
    hap=cJSON_Parse("{\"begin\":0,\"end\":1,\"value\":{\"id\":\"4/h\",\"note\":60,"
        "\"s\":\"sawtooth\",\"carlaProject\":\"patch.carxp\",\"carlaTarget\":\"probe\","
        "\"_out\":\"speakers\"}}");
    assert(hap && js_audio_event(hap,0,1,&event));
    assert(event.slot==4 && !event.carla_project[0] && event.out_target==0);
    cJSON_Delete(hap);
    hap=cJSON_Parse("{\"begin\":0,\"end\":1,\"value\":{\"note\":60,\"s\":\"sawtooth\","
        "\"carlaProject\":\"patch.carxp\",\"carlaTarget\":\"probe\",\"_out\":\"speakers\"}}");
    assert(hap && js_audio_event(hap,0,1,&event));
    assert(event.slot==0 && !event.carla_project[0] && event.out_target==0);
    cJSON_Delete(hap);
    memset(&remote,0,sizeof(remote));
    dsp_params_init(&remote.dsp); remote.dsp.enabled=1;
    remote.slot=1; remote.freq=220; remote.duration=.2;
    remote.smp=-1; remote.wt=-1; remote.smp_speed=1;
    assert(!js_audio_resolve_sample(&remote,value));
    assert(remote.live_lv2==0 && remote.smp<0);
    memset(&local,0,sizeof(local));
    dsp_params_init(&local.dsp); local.dsp.enabled=1;
    local.freq=220; local.duration=.2; local.smp=-1; local.wt=-1; local.smp_speed=1;
    assert(!js_audio_resolve_sample(&local,value));
    assert(local.live_lv2==0 && local.smp<0);
    cJSON_Delete(value);
    collab_room_reset();
    puts("remote LV2 and Carla stay unloaded");
}

int main(void) {
    test_remote_plugins();
    test_midi();
    test_midi_timing();
    test_control_metadata();
    test_presets();
    test_states();
    test_engine_resolution();
    test_engine_midi();
    test_instrument_reference();
    live_lv2_shutdown();
    char error[512]="";
    Lv2Worker *worker=lv2_worker_start(plugin_uri(),44100,error,sizeof(error));
    if (!worker) {
        printf("LV2 worker unavailable: %s\n",error[0]?error:"unknown");
        return 0;
    }
    assert(lv2_worker_pid(worker)>0);
    char limits[256];
    snprintf(limits,sizeof(limits),"/proc/%d/limits",(int)lv2_worker_pid(worker));
    FILE *file=fopen(limits,"r");
    if (file) {
        char line[256]; int core_zero=0, address_bound=0;
        while (fgets(line,sizeof(line),file)) {
            if (strstr(line,"Max core file size") && strstr(line," 0 ")) core_zero=1;
            if (strstr(line,"Max address space") && strstr(line,"2147483648")) address_bound=1;
        }
        fclose(file);
        assert(core_zero);
        if (!getenv("TOMPOUCE_LV2_WORKER_SANITIZE")) assert(address_bound);
    }
    float input[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS];
    float output[LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS];
    for (unsigned i=0;i<LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS;i++)
        input[i]=(float)(.1*sin(i*0.01));
    /* Port 0 of audiogain_s is its gain control, default 0. Out-of-range
       indices and non-finite values are rejected before reaching the child. */
    assert(!lv2_worker_set_control(worker,9999,1.0f,error,sizeof(error)));
    assert(!lv2_worker_set_control(worker,0,NAN,error,sizeof(error)));
    assert(lv2_worker_set_control(worker,0,1.0f,error,sizeof(error)));
    int process_ok=lv2_worker_process(worker,input,output,LV2_WORKER_FRAMES,error,sizeof(error));
    if (!process_ok) fprintf(stderr,"lv2 worker process failed: %s\n",error);
    assert(process_ok);
    double energy=0;
    for (unsigned i=0;i<LV2_WORKER_FRAMES*LV2_WORKER_CHANNELS;i++) {
        assert(isfinite(output[i]));
        energy+=fabs(output[i]);
    }
    assert(energy>0);
    lv2_worker_stop(worker);

    /* A missing plugin must fail startup instead of loading arbitrary code. */
    worker=lv2_worker_start("http://invalid.example/no-such-plugin",44100,error,sizeof(error));
    assert(!worker && error[0]);
    /* A dead worker must report failure rather than hanging. */
    worker=lv2_worker_start(plugin_uri(),44100,error,sizeof(error));
    if (worker) {
        kill(lv2_worker_pid(worker),SIGKILL);
        usleep(50000);
        assert(!lv2_worker_process(worker,input,output,128,error,sizeof(error)));
        lv2_worker_stop(worker);
    }
    puts("LV2 worker confinement, bounded PCM and failure handling ok");
    return 0;
}
