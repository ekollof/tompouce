/* Dominant MIDI routing: commit flags plus threaded scheduler-to-ALSA
   delivery. The capture ring observes scheduling intent with or without
   ALSA hardware, so this runs anywhere. */
#include "../src/audio.c"
#include "../src/scheduler.c"
#include "midi.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <alsa/asoundlib.h>
#include <sys/stat.h>
#include <time.h>

static int switchangel_receiver(snd_seq_t **receiver, int *rport);

static double monotonic(void) {
    struct timespec now; assert(!clock_gettime(CLOCK_MONOTONIC,&now));
    return now.tv_sec+now.tv_nsec/1e9;
}

/* Advance the synthetic audio clock at (approximately) real time.

   The scheduler threads fill query windows against `audio_time`, and
   `event_queue_push` drops events whose time has already passed. Pumping the
   callback as fast as the CPU allows moves `audio_time` far ahead of the
   generator, so window fills arrive "late" and are discarded — an artifact of
   the harness, since production paces the callback from the audio device.
   Sleeping for the block duration keeps the two clocks aligned and makes
   delivery deterministic without relaxing any assertion. */
static void pump_realtime(int frames) {
    static float output[256*2];
    assert(frames > 0 && frames <= 256);
    pa_callback(NULL,output,frames,NULL,0,NULL);
    struct timespec nap = {0,(long)((double)frames/SR*1e9)};
    while (nanosleep(&nap,&nap) != 0 && errno == EINTR) {}
}

static void *capture_writer(void *argument) {
    int channel = *(int *)argument;
    for (int i = 0; i < 200; i++) midi_cc(channel, 74, i % 128);
    return NULL;
}
static void *batch_writer(void *argument) {
    (void)argument;
    const unsigned char transaction[5][2]={{99,1},{98,2},{6,64},{101,127},{100,127}};
    for (int i=0;i<100;i++) midi_cc_batch(4,transaction,5);
    return NULL;
}

static void test_capture_concurrency(void) {
    /* Run before MIDI startup: these sends cannot reach any hardware. */
    pthread_t writers[4]; int channels[] = {0,1,2,3};
    midi_capture_enable(1);
    for (int i = 0; i < 4; i++) assert(!pthread_create(&writers[i], NULL, capture_writer, &channels[i]));
    for (int i = 0; i < 100; i++) {
        MidiCaptured snapshot[8];
        assert(midi_captured_all(snapshot,8) <= 800);
    }
    for (int i = 0; i < 4; i++) assert(!pthread_join(writers[i], NULL));
    MidiCaptured seen[800]; int counts[4] = {0};
    assert(midi_captured_all(seen,800) == 800);
    for (int i = 0; i < 800; i++) {
        assert(seen[i].kind == MIDI_CAP_CC && seen[i].chan >= 0 && seen[i].chan < 4);
        assert(seen[i].d1 == 74 && seen[i].d2 == counts[seen[i].chan] % 128);
        counts[seen[i].chan]++;
    }
    for (int i = 0; i < 4; i++) assert(counts[i] == 200);
    midi_capture_enable(1);
    assert(!pthread_create(&writers[0],NULL,capture_writer,&channels[0]));
    assert(!pthread_create(&writers[1],NULL,batch_writer,NULL));
    assert(!pthread_join(writers[0],NULL) && !pthread_join(writers[1],NULL));
    assert(midi_captured_all(seen,800)==700);
    int batches=0;
    for (int i=0;i<700;i++) if (seen[i].chan==4) {
        const int expected[5]={99,98,6,101,100};
        assert(i+5<=700);
        for (int j=0;j<5;j++) assert(seen[i+j].chan==4 && seen[i+j].d1==expected[j]);
        i+=4; batches++;
    }
    assert(batches==100);
    midi_capture_enable(1);
    const unsigned char invalid[2][2]={{74,64},{75,128}};
    midi_cc_batch(0,invalid,2);
    assert(!midi_captured_all(NULL,0)); /* Validate all before any send. */
    midi_capture_enable(0);
}

static void isolate_environment(void) {
    char root[]="/tmp/tompouce-midi-XXXXXX";
    assert(mkdtemp(root));
    char banks[512], cache[512];
    assert(snprintf(banks,sizeof(banks),"%s/banks",root)>0);
    assert(snprintf(cache,sizeof(cache),"%s/cache",root)>0);
    assert(!mkdir(banks,0700) && !mkdir(cache,0700));
    assert(setenv("XDG_CONFIG_HOME",root,1)==0);
    assert(setenv("XDG_CACHE_HOME",cache,1)==0);
    assert(setenv("TOMPOUCE_BANKS",banks,1)==0);
}

typedef struct { int midi_only, chan, note, osc_only, csound_only; double gain; } CommittedNote;

static int collect_committed(CommittedNote *out, int capacity) {
    int count=0;
    for (QNode *node=qhead;node && count<capacity;node=node->next) {
        if (node->ev.control_only || node->ev.eviction_only) continue;
        out[count++]=(CommittedNote){node->ev.midi_only,node->ev.midi_chan,node->ev.midi_note,
            node->ev.osc_only,node->ev.csound_only,node->ev.gain};
    }
    return count;
}

static void schedule_loaded(int want_depth) {
    unsigned generation=event_queue_generation();
    assert(js_audio_schedule(tracks[0].javascript,0,0,generation));
    /* Immediate (MIDI/OSC/Csound/rest) events commit synchronously; source
       haps need their preparation drained. */
    for (int i=0;i<2000 && event_queue_depth()<want_depth;i++) {
        if (!prepare_queued_audio(0)) {
            struct timespec pause={.tv_nsec=1000000}; nanosleep(&pause,NULL);
        }
    }
}

static void test_commit_routing(void) {
    CommittedNote notes[16];
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    assert(prep_pool_start(0,0));
#ifdef HAVE_CSOUND
    /* First: engine creation happens in a quiet process (worker spawn timing
       under sanitizers degrades with heap churn). */
    fprintf(stderr,"DBG plain-csound\n");
    assert(track_load_from_code("await loadCsound`instr ComboTone\\na1 oscili p5,p4\\nout a1,a1\\nendin`; note('c3')"));
    fprintf(stderr,"DBG plain-csound ok\n");
    assert(track_load_from_code("await loadCsound`instr ComboTone\\na1 oscili p5,p4\\nout a1,a1\\nendin`; note('c3').csound('ComboTone')"));
    schedule_loaded(1);
    event_queue_clear();
    assert(track_load_from_code("note(60).midi().csound('ComboTone')"));
    schedule_loaded(1);
    assert(collect_committed(notes,16)==1);
    assert(notes[0].midi_only && notes[0].csound_only && !notes[0].osc_only);
    assert(notes[0].chan==0 && notes[0].note==60);
    event_queue_clear();
#endif
    assert(track_load_from_code("note(\"60 62\").midi()"));
    schedule_loaded(2);
    assert(collect_committed(notes,16)==2);
    for (int i=0;i<2;i++) {
        assert(notes[i].midi_only && notes[i].chan==0 && !notes[i].osc_only && !notes[i].csound_only);
        assert(notes[i].note==60+i*2);
    }
    event_queue_clear();
    assert(track_load_from_code("note(60).midi().carla('patch.carxp','probe')"));
    schedule_loaded(1);
    assert(qhead && qhead->ev.midi_only && !strcmp(qhead->ev.midi_port,"*"));
    event_queue_clear();
    assert(track_load_from_code("note(60).midi('PipeWire').carla('patch.carxp','probe')"));
    schedule_loaded(1);
    assert(qhead && !strcmp(qhead->ev.midi_port,"PipeWire"));
    event_queue_clear();
    assert(track_load_from_code("note(60).midi()"));
    schedule_loaded(1);
    assert(qhead && qhead->ev.midi_port[0]==0);
    event_queue_clear();
    assert(track_load_from_code("note(60).midichan(3).midi()"));
    schedule_loaded(1);
    assert(collect_committed(notes,16)==1);
    assert(notes[0].midi_only && notes[0].chan==2 && notes[0].note==60);
    event_queue_clear();
    assert(track_load_from_code("note(60).s('sine').midi()"));
    schedule_loaded(1);
    assert(collect_committed(notes,16)==1);
    assert(notes[0].midi_only && notes[0].note==60);
    event_queue_clear();
    assert(track_load_from_code("note(60).s('sine').midichan(1)"));
    schedule_loaded(1);
    assert(collect_committed(notes,16)==1);
    assert(!notes[0].midi_only && notes[0].chan==0 && notes[0].note==60);
    event_queue_clear();
    assert(track_load_from_code("note(60).midi().osc()"));
    schedule_loaded(1);
    assert(collect_committed(notes,16)==1);
    assert(notes[0].midi_only && notes[0].osc_only && !notes[0].csound_only);
    event_queue_clear();
    assert(track_load_from_code("note(60).gain(1).velocity(.5).midi()"));
    schedule_loaded(1);
    assert(collect_committed(notes,16)==1);
    assert(notes[0].midi_only && fabs(notes[0].gain-.5)<1e-12);
    event_queue_clear();
    assert(track_load_from_code("note(60).midi({midichannel: 4})"));
    schedule_loaded(1);
    assert(collect_committed(notes,16)==1);
    assert(notes[0].midi_only && notes[0].chan==3);
    event_queue_clear();
    assert(track_load_from_code("s('~').midi()"));
    schedule_loaded(0);
    assert(collect_committed(notes,16)==0);
    event_queue_clear();
    assert(!track_load_from_code("note(60).midi(note(61))"));
    event_queue_clear();
    puts("midi commit: dominance flags, channels, combos, rests and Pattern rejection ok");
}

static int wait_captured(int want_ons, double timeout_s, int *peak_voices) {
    double end=monotonic()+timeout_s;
    static MidiCapturedNote seen[512];
    for (;;) {
        pump_realtime(128);
        if (peak_voices) {
            int live=audio_active_voices();
            if (live>*peak_voices) *peak_voices=live;
        }
        unsigned total=midi_captured_notes(seen,512);
        int ons=0;
        for (unsigned i=0;i<total && i<512;i++) ons+=seen[i].on!=0;
        if (ons>=want_ons) return 1;
        if (monotonic()>=end) return 0;
    }
}

static void test_threaded_delivery(void) {
    midi_init();
    midi_capture_enable(1);
    scheduler_init();
    audio_toggle_play(1);
    int peak_voices=0;
    assert(track_load_from_code("note(\"60 62 64\").gain(1).velocity(.5).midi()"));
    assert(wait_captured(6,30,&peak_voices));
    for (int i=0;i<500;i++) {
        pump_realtime(128);
        int live=audio_active_voices();
        if (live>peak_voices) peak_voices=live;
    }
    assert(peak_voices==0);
    MidiCapturedNote seen[512];
    unsigned total=midi_captured_notes(seen,512);
    /* The transport can join mid-cycle, so onsets follow the pattern rotation
       rather than starting at its head. */
    int rotation[6]={-1,-1,-1,-1,-1,-1},gathered=0;
    for (unsigned i=0;i<total && i<512 && gathered<6;i++) {
        if (!seen[i].on) continue;
        assert(seen[i].chan==0 && seen[i].vel==64);
        assert(seen[i].note==60 || seen[i].note==62 || seen[i].note==64);
        rotation[gathered++]=seen[i].note;
    }
    assert(gathered==6);
    for (int i=1;i<6;i++) {
        int want=rotation[i-1]==64?60:rotation[i-1]+2;
        assert(rotation[i]==want);
    }
    /* Every on is eventually paired with its off. */
    int cursor=0;
    for (int r=0;r<6;r++) {
        int off=0;
        for (unsigned i=(unsigned)cursor;i<total && i<512;i++)
            if (!seen[i].on && seen[i].note==rotation[r]) { off=1; cursor=(int)i+1; break; }
        assert(off);
    }
    /* Real producer/consumer routing fans out once per message, without
       introducing local voices, and retains every admitted channel's off. */
    midi_capture_enable(1);
    assert(track_load_from_code("note(72).fast(4).midi({midichannel:[2,4]})"));
    assert(wait_captured(4,10,&peak_voices) && peak_voices==0);
    int multi_offs=0; double deadline=monotonic()+10;
    do {
        pump_realtime(128);
        total=midi_captured_notes(seen,512); multi_offs=0;
        for (unsigned i=0;i<total && i<512;i++) if (!seen[i].on && seen[i].note==72) multi_offs++;
    } while (multi_offs<4 && monotonic()<deadline);
    assert(multi_offs>=4);
    int multi_ons=0;
    for (unsigned i=0;i<total && i<512 && multi_ons<4;i++) if (seen[i].on && seen[i].note==72) {
        assert(seen[i].chan==(multi_ons%2?3:1)); multi_ons++;
    }
    assert(multi_ons==4);
    /* Legacy local-plus-ALSA path still sounds and emits. */
    assert(track_load_from_code("note(67).s('sine').midichan(2)"));
    int found67=0;
    double end67=monotonic()+30;
    static MidiCapturedNote seen67[512];
    for (;;) {
        pump_realtime(128);
        unsigned total67=midi_captured_notes(seen67,512);
        for (unsigned i=0;i<total67 && i<512;i++)
            if (seen67[i].on && seen67[i].chan==1 && seen67[i].note==67) found67=1;
        if (found67) break;
        assert(monotonic()<end67);
    }
    int sounded=0;
    for (int i=0;i<2000 && !sounded;i++) {
        pump_realtime(128);
        if (audio_active_voices()>0) sounded=1;
    }
    assert(sounded);
    assert(found67);
    scheduler_shutdown();
    midi_capture_enable(0);
    puts("midi delivery: ordered notes with velocity, no local voices, legacy path intact");
}

static void test_short_gate_and_bounds(void) {
    /* A fresh owned output has no subscribers. Keep the engine clock frozen
       until the note is queued, then cross its 1ms gate in one callback. */
    midi_shutdown(); midi_init(); midi_capture_enable(1);
    double start=audio_time_now();
    midi_note_for(0,60,64,.001);
    pump_realtime(128);
    MidiCapturedNote notes[4];
    for (int i=0;i<100 && midi_captured_notes(notes,4)<2;i++) {
        struct timespec pause={0,1000000}; nanosleep(&pause,NULL);
    }
    assert(midi_captured_notes(notes,4)==2 && notes[0].on && !notes[1].on);
    assert(notes[1].at-start<.01); /* The old 50ms floor cannot pass. */
    midi_capture_enable(1);
    midi_note_for(0,60,64,NAN); midi_note_for(0,60,64,-1); midi_note_for(0,60,64,INFINITY);
    assert(midi_captured_notes(notes,4)==0);
    /* Filling the bounded queue must reject the next on, rather than emit
       a note whose off can never be queued. Do not advance the clock. */
    for (int i=0;i<1023;i++) midi_note_for(0,60,64,100);
    const unsigned char channels[]={2,0};
    midi_notes_for(channels,2,60,64,100);
    assert(midi_captured_notes(NULL,0)==1023); /* Reject the whole fan-out. */
    midi_notes_for(channels,1,60,64,100);
    midi_note_for(0,60,64,100);
    assert(midi_captured_notes(NULL,0)==1024);
    midi_capture_enable(0); midi_shutdown();
    event_queue_clear(); audio_time=0;
    assert(!track_load_from_code("await midimaps(Object.fromEntries(Array.from({length:33},(_,i)=>['m'+i,{}]))); note(60)"));
    assert(!track_load_from_code("defaultmidimap(Object.fromEntries(Array.from({length:129},(_,i)=>['c'+i,i]))); note(60)"));
    assert(track_load_from_code("note(60).nrpnn(Array(257).fill(1)).nrpv(64).midibend(.5).midi()"));
    schedule_loaded(1);
    assert(qhead && !qhead->ev.midi_nrpn_count && !qhead->ev.midi_has_bend && !qhead->ev.midi_cycle_start);
    event_queue_clear();
    assert(track_load_from_code("note(60).set({_midiMapped:Array(33).fill({ccn:74,ccv:.5})}).midi()"));
    schedule_loaded(0); assert(!qhead);
    event_queue_clear();
    assert(track_load_from_code("note(60).midi({midichannel:Array(17).fill(1)})"));
    schedule_loaded(0); assert(!qhead);
    event_queue_clear();
}

/* Receive only this process's own output: no discovery-by-name connection
   to another running engine and no external hardware or audio device. */
static volatile double load_sink;
static void *busy_load(void *arg) {
    (void)arg;
    double value=1;
    for (int i=0;i<20000000;i++) value=sqrt(value+1.0000001);
    load_sink=value;
    return NULL;
}

/* Same owned ALSA receiver, but with CPU contention from two owned threads.
   Note-offs must still be delivered before the 30 ms audio-time deadline. */
static void test_note_off_under_load(void) {
    midi_shutdown(); midi_init();
    if (!midi_ready()) { puts("SKIP note-off under load: no ALSA sequencer"); return; }
    snd_seq_t *receiver=NULL;
    assert(snd_seq_open(&receiver,"default",SND_SEQ_OPEN_INPUT,SND_SEQ_NONBLOCK)>=0);
    snd_seq_set_client_name(receiver,"tompouce-noteoff-load-qa");
    int port=snd_seq_create_simple_port(receiver,"owned receiver",
        SND_SEQ_PORT_CAP_WRITE|SND_SEQ_PORT_CAP_SUBS_WRITE,SND_SEQ_PORT_TYPE_MIDI_GENERIC|SND_SEQ_PORT_TYPE_APPLICATION);
    assert(port>=0);
    snd_seq_client_info_t *client; snd_seq_client_info_alloca(&client);
    snd_seq_client_info_set_client(client,-1);
    int sender=-1,sender_port=-1;
    while (snd_seq_query_next_client(receiver,client)>=0) {
        if (snd_seq_client_info_get_pid(client)!=(int)getpid() || strcmp(snd_seq_client_info_get_name(client),"tompouce")) continue;
        snd_seq_port_info_t *info; snd_seq_port_info_alloca(&info);
        snd_seq_port_info_set_client(info,snd_seq_client_info_get_client(client));
        snd_seq_port_info_set_port(info,-1);
        while (snd_seq_query_next_port(receiver,info)>=0) if (!strcmp(snd_seq_port_info_get_name(info),"out")) {
            assert(sender<0);
            sender=snd_seq_client_info_get_client(client); sender_port=snd_seq_port_info_get_port(info);
        }
    }
    assert(sender>=0 && snd_seq_connect_from(receiver,port,sender,sender_port)>=0);
    pthread_t threads[2];
    for (int i=0;i<2;i++) assert(!pthread_create(&threads[i],NULL,busy_load,NULL));
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    const unsigned char channels[]={1,3,5,7};
    midi_capture_enable(1);
    midi_notes_for_port(channels,4,64,110,.02,"tompouce-noteoff-load-qa");
    int ons=0,offs=0; double first=monotonic();
    while (offs<4 && monotonic()-first<3) {
        snd_seq_event_t *event=NULL;
        while (snd_seq_event_input(receiver,&event)>=0 && event) {
            if (event->type==SND_SEQ_EVENT_NOTEON) ons++;
            else if (event->type==SND_SEQ_EVENT_NOTEOFF) {
                assert(ons==4 && offs<4);
                assert(audio_time_now()>=.02 && audio_time_now()<.03);
                offs++;
            }
        }
        if (offs<4) pump_realtime(128);
    }
    assert(ons==4 && offs==4);
    /* Second phase: the same owned receiver and CPU contention, but with a
       scheduler-generated dominant MIDI pattern instead of the direct API.
       This covers generation, queue publication, the consumer and the MIDI
       worker together. clip(0.04) at 120 bpm makes each fast(4) note 20 ms. */
    event_queue_clear();
    midi_capture_enable(1);
    scheduler_init();
    assert(track_load_from_code("note(64).fast(4).midiport('tompouce-noteoff-load-qa').midi().clip(0.04)"));
    int scheduled_ons=0,scheduled_offs=0;
    double scheduled_start=monotonic();
    while (scheduled_offs<4 && monotonic()-scheduled_start<8) {
        snd_seq_event_t *event=NULL;
        while (snd_seq_event_input(receiver,&event)>=0 && event) {
            if (event->type==SND_SEQ_EVENT_NOTEON && event->data.note.note==64)
                scheduled_ons++;
            else if (event->type==SND_SEQ_EVENT_NOTEOFF && event->data.note.note==64)
                scheduled_offs++;
        }
        if (scheduled_offs<4) pump_realtime(128);
    }
    assert(scheduled_ons>=4 && scheduled_offs>=4);
    /* The capture ring records the actual send time. Receiver reads can be
       batched under CPU load and sanitizers, so pair capture timestamps
       instead of comparing when the test happened to read the event. */
    MidiCapturedNote captured_notes[512];
    unsigned captured_count=midi_captured_notes(captured_notes,512);
    int captured_pairs=0, have_on=0; double captured_on=0;
    for (unsigned i=0;i<captured_count;i++) {
        if (captured_notes[i].note!=64) continue;
        if (captured_notes[i].on) { captured_on=captured_notes[i].at; have_on=1; }
        else if (have_on) {
            assert(captured_notes[i].at-captured_on>=.019);
            assert(captured_notes[i].at-captured_on<.031);
            captured_pairs++; have_on=0;
        }
    }
    assert(captured_pairs>=4);
    scheduler_shutdown();
    for (int i=0;i<2;i++) pthread_join(threads[i],NULL);
    midi_capture_enable(0); snd_seq_close(receiver); midi_shutdown();
    audio_toggle_play(0); event_queue_clear();
    puts("note-off delivery holds under CPU load for scheduler and direct sends");
}

static void test_channel_note_off_loopback(void) {
    midi_shutdown(); midi_init();
    if (!midi_ready()) { puts("SKIP channel note-off loopback: no ALSA sequencer"); return; }
    snd_seq_t *receiver=NULL;
    assert(snd_seq_open(&receiver,"default",SND_SEQ_OPEN_INPUT,SND_SEQ_NONBLOCK)>=0);
    snd_seq_set_client_name(receiver,"tompouce-channel-timing-qa");
    int port=snd_seq_create_simple_port(receiver,"owned receiver",
        SND_SEQ_PORT_CAP_WRITE|SND_SEQ_PORT_CAP_SUBS_WRITE,SND_SEQ_PORT_TYPE_MIDI_GENERIC|SND_SEQ_PORT_TYPE_APPLICATION);
    assert(port>=0);
    snd_seq_client_info_t *client; snd_seq_client_info_alloca(&client);
    snd_seq_client_info_set_client(client,-1);
    int sender=-1,sender_port=-1;
    while (snd_seq_query_next_client(receiver,client)>=0) {
        if (snd_seq_client_info_get_pid(client)!=(int)getpid() || strcmp(snd_seq_client_info_get_name(client),"tompouce")) continue;
        snd_seq_port_info_t *info; snd_seq_port_info_alloca(&info);
        snd_seq_port_info_set_client(info,snd_seq_client_info_get_client(client));
        snd_seq_port_info_set_port(info,-1);
        while (snd_seq_query_next_port(receiver,info)>=0) if (!strcmp(snd_seq_port_info_get_name(info),"out")) {
            assert(sender<0);
            sender=snd_seq_client_info_get_client(client); sender_port=snd_seq_port_info_get_port(info);
        }
    }
    assert(sender>=0 && snd_seq_connect_from(receiver,port,sender,sender_port)>=0);
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    const unsigned char channels[]={2,0,2};
    midi_capture_enable(1);
    midi_notes_for_port(channels,3,67,100,.02,"tompouce-channel-timing-qa");
    int ons=0,offs=0; double first=monotonic();
    while (offs<3 && monotonic()-first<2) {
        snd_seq_event_t *event=NULL;
        while (snd_seq_event_input(receiver,&event)>=0 && event) {
            if (event->type==SND_SEQ_EVENT_NOTEON) {
                assert(ons<3 && event->data.note.channel==channels[ons++]);
                assert(event->data.note.note==67 && event->data.note.velocity==100);
            } else if (event->type==SND_SEQ_EVENT_NOTEOFF) {
                assert(ons==3 && offs<3 && event->data.note.channel==channels[offs++]);
                assert(event->data.note.note==67);
                assert(audio_time_now()>=.02 && audio_time_now()<.03);
            }
        }
        if (offs<3) pump_realtime(128);
    }
    assert(ons==3 && offs==3);
    MidiCapturedNote notes[8];
    assert(midi_captured_notes(notes,8)==6);
    for (int i=0;i<3;i++) {
        assert(notes[i].on && !notes[i+3].on);
        assert(notes[i].chan==channels[i] && notes[i+3].chan==channels[i]);
    }
    const unsigned char invalid[]={0,16};
    midi_capture_enable(1);
    midi_notes_for(invalid,2,67,100,.02);
    midi_notes_for(channels,17,67,100,.02);
    midi_notes_for(NULL,1,67,100,.02);
    assert(!midi_captured_notes(NULL,0));
    midi_capture_enable(0); snd_seq_close(receiver); midi_shutdown();
    audio_toggle_play(0); event_queue_clear();
    puts("channel fan-out reaches owned ALSA receiver in order; every 20ms note-off arrives before 30ms of audio time");
}

static int midi_web_client_id(snd_seq_t *seq) {
    snd_seq_client_info_t *client;
    snd_seq_client_info_alloca(&client);
    snd_seq_client_info_set_client(client, -1);
    while (snd_seq_query_next_client(seq, client) >= 0) {
        if (snd_seq_client_info_get_pid(client) == (int)getpid() &&
            !strcmp(snd_seq_client_info_get_name(client), "tompouce"))
            return snd_seq_client_info_get_client(client);
    }
    return -1;
}

/* Same WebMIDI-style output list the engine uses: writable MIDI-generic ports,
   excluding the engine's own client and the ALSA system client. */
static int midi_output_index(snd_seq_t *seq, int engine, int target_client, int target_port) {
    int index = 0;
    snd_seq_client_info_t *client;
    snd_seq_client_info_alloca(&client);
    snd_seq_client_info_set_client(client, -1);
    while (snd_seq_query_next_client(seq, client) >= 0) {
        int c = snd_seq_client_info_get_client(client);
        if (c == engine || c == SND_SEQ_CLIENT_SYSTEM) continue;
        snd_seq_port_info_t *info;
        snd_seq_port_info_alloca(&info);
        snd_seq_port_info_set_client(info, c);
        snd_seq_port_info_set_port(info, -1);
        while (snd_seq_query_next_port(seq, info) >= 0) {
            unsigned caps = snd_seq_port_info_get_capability(info);
            unsigned type = snd_seq_port_info_get_type(info);
            if (!(caps & SND_SEQ_PORT_CAP_WRITE) ||
                !(type & SND_SEQ_PORT_TYPE_MIDI_GENERIC)) continue;
            if (c == target_client && snd_seq_port_info_get_port(info) == target_port)
                return index;
            index++;
        }
    }
    return -1;
}

static void test_external_message_breadth(void) {
    midi_shutdown(); midi_init();
    if (!midi_ready()) { puts("SKIP external message breadth: no ALSA sequencer"); return; }
    snd_seq_t *receivers[2]={NULL,NULL};
    int ports[2]={-1,-1};
    for (int i=0;i<2;i++) {
        assert(snd_seq_open(&receivers[i],"default",SND_SEQ_OPEN_INPUT,SND_SEQ_NONBLOCK)>=0);
        char name[64];
        snprintf(name,sizeof(name),"tompouce-%smessage-breadth-%d",i?"IAC-":"",i);
        snd_seq_set_client_name(receivers[i],name);
        ports[i]=snd_seq_create_simple_port(receivers[i],"owned receiver",
            SND_SEQ_PORT_CAP_WRITE|SND_SEQ_PORT_CAP_SUBS_WRITE,SND_SEQ_PORT_TYPE_MIDI_GENERIC|SND_SEQ_PORT_TYPE_APPLICATION);
        assert(ports[i]>=0);
    }
    int sender=-1,sender_port=-1;
    snd_seq_client_info_t *client; snd_seq_client_info_alloca(&client);
    snd_seq_client_info_set_client(client,-1);
    while (snd_seq_query_next_client(receivers[0],client)>=0) {
        if (snd_seq_client_info_get_pid(client)!=(int)getpid() ||
            strcmp(snd_seq_client_info_get_name(client),"tompouce")) continue;
        snd_seq_port_info_t *info; snd_seq_port_info_alloca(&info);
        snd_seq_port_info_set_client(info,snd_seq_client_info_get_client(client));
        snd_seq_port_info_set_port(info,-1);
        while (snd_seq_query_next_port(receivers[0],info)>=0)
            if (!strcmp(snd_seq_port_info_get_name(info),"out")) {
                assert(sender<0);
                sender=snd_seq_client_info_get_client(client);
                sender_port=snd_seq_port_info_get_port(info);
            }
    }
    assert(sender>=0);
    for (int i=0;i<2;i++)
        assert(snd_seq_connect_from(receivers[i],ports[i],sender,sender_port)>=0);
    /* Without a selector the web prefers an IAC output, else the first.
       Receiver 1 is named to be the IAC subscriber here. */
    midi_bend(2,4096);
    midi_touch(2,77);
    midi_transport(1); midi_transport(2); midi_transport(4);
    int bend=0,touch=0,clock=0,start=0,stop=0;
    double first=monotonic();
    while ((!bend || !touch || !clock || !start || !stop) && monotonic()-first<2) {
        snd_seq_event_t *event=NULL;
        while (snd_seq_event_input(receivers[1],&event)>=0 && event) {
            switch (event->type) {
            case SND_SEQ_EVENT_PITCHBEND:
                assert(event->data.control.channel==2 && event->data.control.value==4096);
                bend++; break;
            case SND_SEQ_EVENT_CHANPRESS:
                assert(event->data.control.channel==2 && event->data.control.value==77);
                touch++; break;
            case SND_SEQ_EVENT_CLOCK: clock++; break;
            case SND_SEQ_EVENT_START: start++; break;
            case SND_SEQ_EVENT_STOP: stop++; break;
            default: break;
            }
        }
        if (!bend || !touch || !clock || !start || !stop) usleep(2000);
    }
    assert(bend && touch && clock && start && stop);
    /* Default selection reaches the IAC subscriber only. */
    midi_cc(4,74,64);
    int seen[2]={0,0};
    first=monotonic();
    while (!seen[1] && monotonic()-first<2) {
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.channel==4 && event->data.control.param==74 &&
                    event->data.control.value==64) seen[i]=1;
        }
        if (!seen[1]) usleep(2000);
    }
    assert(seen[1] && !seen[0]);
    /* "*" is the explicit native broadcast opt-in. */
    midi_cc_port(4,78,68,"*");
    int broadcast[2]={0,0};
    first=monotonic();
    while ((!broadcast[0] || !broadcast[1]) && monotonic()-first<2) {
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.channel==4 && event->data.control.param==78 &&
                    event->data.control.value==68) broadcast[i]=1;
        }
        if (!broadcast[0] || !broadcast[1]) usleep(2000);
    }
    assert(broadcast[0] && broadcast[1]);
    /* Explicit selector reaches only the matching subscriber. */
    midi_cc_port(4,75,65,"message-breadth-0");
    int selected[2]={0,0};
    first=monotonic();
    while (!selected[0] && monotonic()-first<1) {
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.channel==4 && event->data.control.param==75 &&
                    event->data.control.value==65) selected[i]=1;
        }
        if (!selected[0]) usleep(2000);
    }
    assert(selected[0] && !selected[1]);
    /* Numeric selectors index the same writable MIDI-generic output list that
       WebMIDI exposes, independent of ALSA subscription state. */
    int numeric_index=midi_output_index(receivers[0],sender,
        snd_seq_client_id(receivers[0]),ports[0]);
    assert(numeric_index>=0);
    char numeric_selector[16];
    snprintf(numeric_selector,sizeof(numeric_selector),"#%d",numeric_index);
    midi_cc_port(4,77,67,numeric_selector);
    int numeric[2]={0,0};
    first=monotonic();
    while (!numeric[0] && monotonic()-first<1) {
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.channel==4 && event->data.control.param==77 &&
                    event->data.control.value==67) numeric[i]=1;
        }
        if (!numeric[0]) usleep(2000);
    }
    assert(numeric[0] && !numeric[1]);
    /* An unmatched selector drops instead of broadcasting. */
    midi_cc_port(4,76,66,"no-such-subscriber");
    int dropped[2]={0,0};
    first=monotonic();
    while (monotonic()-first<.1) {
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.param==76) dropped[i]=1;
        }
        usleep(2000);
    }
    assert(!dropped[0] && !dropped[1]);
    /* Selected note-offs retain the same destination. */
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    unsigned char chan=4;
    midi_notes_for_port(&chan,1,61,100,.02,"message-breadth-1");
    int notes[2][2]={{0,0},{0,0}};
    first=monotonic();
    while ((notes[1][0]<1 || notes[1][1]<1) && monotonic()-first<2) {
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event) {
                if (event->type==SND_SEQ_EVENT_NOTEON && event->data.note.note==61) notes[i][0]++;
                else if (event->type==SND_SEQ_EVENT_NOTEOFF && event->data.note.note==61) notes[i][1]++;
            }
        }
        if (notes[1][0]<1 || notes[1][1]<1) pump_realtime(128);
    }
    assert(notes[1][0]==1 && notes[1][1]==1);
    assert(notes[0][0]==0 && notes[0][1]==0);
    audio_toggle_play(0); event_queue_clear();
    /* The scheduler-carried midiport reaches dispatch, not just the direct
       send helper. */
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    scheduler_init();
    assert(track_load_from_code("note(60).ccn(74).ccv(.25).midiport('message-breadth-0').midi()"));
    int scheduled[2]={0,0};
    first=monotonic();
    while (!scheduled[0] && monotonic()-first<5) {
        pump_realtime(128);
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.param==74 && event->data.control.value==32)
                    scheduled[i]=1;
        }
    }
    assert(scheduled[0] && !scheduled[1]);
    scheduler_shutdown(); audio_toggle_play(0); event_queue_clear();
    /* The same default IAC/first selection applies to scheduler events. */
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    scheduler_init();
    assert(track_load_from_code("note(60).ccn(79).ccv(.5).midi()"));
    int defaults[2]={0,0};
    first=monotonic();
    while (!defaults[1] && monotonic()-first<5) {
        pump_realtime(128);
        for (int i=0;i<2;i++) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receivers[i],&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.param==79 && event->data.control.value==64)
                    defaults[i]=1;
        }
    }
    assert(defaults[1] && !defaults[0]);
    scheduler_shutdown(); audio_toggle_play(0); event_queue_clear();
    for (int i=0;i<2;i++) snd_seq_close(receivers[i]);
    midi_shutdown();
    puts("bend, aftertouch and transport reach the IAC-preferring default; named/indexed and broadcast routing are distinct");
}

static void test_midi_unconnected_output(void) {
    midi_shutdown(); midi_init();
    if (!midi_ready()) { puts("SKIP unconnected MIDI output: no ALSA sequencer"); return; }
    snd_seq_t *out=NULL;
    assert(snd_seq_open(&out,"default",SND_SEQ_OPEN_INPUT,SND_SEQ_NONBLOCK)>=0);
    snd_seq_set_client_name(out,"tompouce-IAC-webmidi-qa");
    int port=snd_seq_create_simple_port(out,"dest",
        SND_SEQ_PORT_CAP_WRITE|SND_SEQ_PORT_CAP_SUBS_WRITE,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC|SND_SEQ_PORT_TYPE_APPLICATION);
    assert(port>=0);
    int engine=midi_web_client_id(out);
    assert(engine>=0);
    int index=midi_output_index(out,engine,snd_seq_client_id(out),port);
    assert(index>=0);
    /* The IAC-named writable output is the web-compatible default even when a
       Midi-Bridge subscriber is present; the bridge stays reachable by its
       explicit name. */
    snd_seq_t *subscriber=NULL;
    int subscriber_port=-1;
    int subscribed=switchangel_receiver(&subscriber,&subscriber_port);
    if (subscribed) {
        midi_cc(4,81,71);
        int got=0; double first=monotonic();
        while (!got && monotonic()-first<1) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(out,&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.param==81 && event->data.control.value==71) got=1;
            if (!got) usleep(2000);
        }
        assert(got);
        int leaked=0; first=monotonic();
        while (monotonic()-first<.05) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(subscriber,&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.param==81) leaked=1;
            usleep(2000);
        }
        assert(!leaked);
        midi_cc_port(4,85,75,"Midi-Bridge");
        int explicit_bridge=0; first=monotonic();
        while (!explicit_bridge && monotonic()-first<1) {
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(subscriber,&event)>=0 && event)
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.param==85 && event->data.control.value==75) explicit_bridge=1;
            if (!explicit_bridge) usleep(2000);
        }
        assert(explicit_bridge);
        snd_seq_close(subscriber);
    }
    /* No snd_seq_connect_from: the port is a WebMIDI-style output, not an
       ALSA subscriber. */
    midi_cc_port(4,82,72,"tompouce-IAC-webmidi-qa");
    int named=0; double first=monotonic();
    while (!named && monotonic()-first<1) {
        snd_seq_event_t *event=NULL;
        while (snd_seq_event_input(out,&event)>=0 && event)
            if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                event->data.control.param==82 && event->data.control.value==72) named=1;
        if (!named) usleep(2000);
    }
    assert(named);
    char selector[16];
    snprintf(selector,sizeof(selector),"#%d",index);
    midi_cc_port(4,83,73,selector);
    int indexed=0; first=monotonic();
    while (!indexed && monotonic()-first<1) {
        snd_seq_event_t *event=NULL;
        while (snd_seq_event_input(out,&event)>=0 && event)
            if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                event->data.control.param==83 && event->data.control.value==73) indexed=1;
        if (!indexed) usleep(2000);
    }
    assert(indexed);
    /* No selector uses the same output list: the IAC-named output wins even
       though it has no ALSA subscription. */
    midi_cc(4,84,74);
    int default_selected=0; first=monotonic();
    while (!default_selected && monotonic()-first<1) {
        snd_seq_event_t *event=NULL;
        while (snd_seq_event_input(out,&event)>=0 && event)
            if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                event->data.control.param==84 && event->data.control.value==74) default_selected=1;
        if (!default_selected) usleep(2000);
    }
    assert(default_selected);
    snd_seq_close(out);
    midi_shutdown();
    puts("unsubscribed MIDI outputs are addressable by name and WebMIDI-style index; IAC default and explicit Midi-Bridge differ");
}

static void test_midi_input_stores(void) {
    MidiHeldKey keys[300];
    assert(midi_cc_value(120,0)==0 && midi_cc_value(120,3)==0);
    midi_test_inject(1,2,120,64);
    assert(fabs(midi_cc_value(120,0)-64/127.0)<1e-12);
    assert(fabs(midi_cc_value(120,3)-64/127.0)<1e-12);
    assert(midi_cc_value(120,4)==0);
    assert(midi_cc_value(120,99)==0);
    midi_test_inject(1,5,120,127);
    assert(fabs(midi_cc_value(120,0)-1)<1e-12);
    assert(fabs(midi_cc_value(120,6)-1)<1e-12);
    assert(fabs(midi_cc_value(120,3)-64/127.0)<1e-12);
    midi_test_inject(1,99,120,100);
    midi_test_inject(1,0,200,100);
    assert(fabs(midi_cc_value(120,0)-1)<1e-12);
    midi_test_inject(0,0,60,0);
    assert(midi_take_keys(keys,64,-1)==0);
    midi_test_inject(0,0,60,100);
    midi_test_inject(0,1,62,127);
    assert(midi_peek_keys(keys,64)==2 && keys[0].note==60 && keys[1].note==62);
    assert(midi_peek_keys(keys,64)==2); /* inspection never consumes */
    assert(midi_take_keys(keys,64,1e12)==2);
    assert(keys[0].note==60 && keys[0].chan==1 && fabs(keys[0].vel-100/127.0)<1e-12);
    assert(keys[1].note==62 && keys[1].chan==2 && keys[1].vel==1);
    assert(midi_take_keys(keys,64,1e12)==0);
    midi_test_inject(0,0,64,100);
    assert(midi_take_keys(keys,64,-1)==0);
    assert(midi_take_keys(keys,64,1e12)==1 && keys[0].note==64);
    for (int i=0;i<301;i++) midi_test_inject(0,0,i%128,100);
    assert(midi_take_keys(keys,300,1e12)==256 && keys[0].note==45 && keys[255].note==44);
    puts("midi input stores: merged/per-channel CC, consume-once keys, bounds ok");
}

/* MIDI controller input through real evaluation and queries. CC readers
   follow injected values across cycles; keyboard patterns emit held notes
   once with fixed durations and channel attribution. */
static double committed_lpf(void) {
    for (QNode *node=qhead;node;node=node->next) {
        if (node->ev.control_only || node->ev.eviction_only) continue;
        return node->ev.dsp.p[DSP_LPF];
    }
    return NAN;
}

static void test_midi_input_js(void) {
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    assert(track_load_from_code("const cc = await midin('no-such-device-xyz'); note(60).s('sine').lpf(cc(7).range(0,1000))"));
    schedule_loaded(1);
    assert(fabs(committed_lpf()-0)<1e-9);
    midi_test_inject(1,0,7,64);
    event_queue_clear();
    assert(track_load_from_code("const cc = await midin('no-such-device-xyz'); note(60).s('sine').lpf(cc(7).range(0,1000))"));
    schedule_loaded(1);
    assert(fabs(committed_lpf()-1000*64/127.0)<1e-6);
    midi_test_inject(1,2,8,127);
    event_queue_clear();
    assert(track_load_from_code("const cc = await midin('no-such-device-xyz'); note(60).s('sine').lpf(cc(8,3).range(0,100))"));
    schedule_loaded(1);
    assert(fabs(committed_lpf()-100)<1e-6);
    event_queue_clear();
    assert(!track_load_from_code("await midin(note(60))"));
    assert(!track_load_from_code("await midikeys('no-such-device-xyz')"));
    assert(!track_load_from_code("await midikeys(note(60))"));
    event_queue_clear();
    puts("midi input JS: live CC reads, channels, Pattern rejection, missing-device errors ok");
}

/* Persisted CC state without hardware: injection through a named sender
   writes the sender file (zeros included); ordinal/unnamed senders never
   persist; loading restores reader defaults. */
static void test_midi_persist(void) {
    midi_test_add_sender(41, 0, "PersistBox:0", 1);
    midi_test_add_sender(42, 0, "OtherBox:0", 0);
    midi_test_inject_from(41, 0, 1, 2, 7, 64);
    assert(fabs(midi_cc_value(7, 0) - 64 / 127.0) < 1e-12);
    midi_test_inject_from(41, 0, 1, 2, 9, 0);
    assert(midi_cc_value(9, 0) == 0);
    midi_test_inject_from(42, 0, 1, 2, 11, 100);
    assert(midi_state_load("OtherBox:0") == 0);
    /* Dirty the live stores without saving, then reload: values and zeros
       both come back from the sender file. */
    midi_test_inject(1, 2, 7, 100);
    midi_test_inject(1, 2, 9, 100);
    assert(fabs(midi_cc_value(7, 0) - 100 / 127.0) < 1e-12);
    int loaded = midi_state_load("PersistBox");
    assert(loaded == 4);
    assert(fabs(midi_cc_value(7, 0) - 64 / 127.0) < 1e-12);
    assert(fabs(midi_cc_value(7, 3) - 64 / 127.0) < 1e-12);
    assert(midi_cc_value(9, 0) == 0);
    assert(midi_state_load("") == -1);
    assert(midi_state_load("a/b") == 0);
    assert(midi_restore_sender("PersistBox") == 0);
    puts("midi persist: named-sender files, zeros, ordinal exclusion, load-as-defaults ok");
}

/* Reconnect matching without hardware: exit marks senders dead, unrelated
   traffic is ignored, ordinal senders never revive by name. */
static void test_midi_reconnect(void) {
    midi_test_add_sender(51, 0, "ReBox:0", 1);
    midi_test_add_sender(52, 0, "OrdBox:0", 0);
    assert(midi_test_sender_alive(51, 0) && midi_test_sender_alive(52, 0));
    assert(midi_test_announce(0, 99, 9, NULL) == 0);
    assert(midi_test_sender_alive(51, 0));
    assert(midi_test_announce(0, 51, 0, NULL) == 1);
    assert(!midi_test_sender_alive(51, 0) && midi_test_sender_alive(52, 0));
    assert(midi_test_announce(0, 51, 0, NULL) == 0);
    assert(midi_test_announce(1, 0, 0, "Nope") == 0);
    assert(midi_test_announce(1, 0, 0, "OrdBox") == 0);
    assert(midi_test_announce(1, 0, 0, "ReBox") == 1);
    assert(!midi_test_sender_alive(51, 0));
    assert(midi_test_announce(0, 52, 0, NULL) == 1);
    assert(!midi_test_sender_alive(52, 0));
    puts("midi reconnect: dead-marking, name gating, ordinal exclusion ok");
}

/* Keyboard commit through injected arrivals: held notes voice once with
   channel attribution, then consume so re-queries stay silent. Requires a
   live sender (see the loopback test below); skipped without one. */
static int loopback_sender_ready;
static snd_seq_t *loopback_sender;
static void test_midi_keys_commit(void) {
    if (!loopback_sender_ready) {
        puts("SKIP midi keys commit: no ALSA sequencer");
        return;
    }
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    assert(!track_load_from_code("await midikeys('test-none-xyz')"));
    assert(!midi_open_input(NULL, 999));
    midi_test_inject(0,3,69,110);
    assert(track_load_from_code("const kb = await midikeys('tompouce-midi-loopback'); kb().s('saw')"));
    schedule_loaded(1);
    int voices=0;
    for (QNode *node=qhead;node;node=node->next) {
        if (node->ev.control_only || node->ev.eviction_only) continue;
        voices++;
        assert(fabs(node->ev.freq-440*pow(2,(69-69)/12.0))<1e-9);
        assert(node->ev.midi_chan==3);
        assert(fabs(node->ev.gain-.8*110/127.0)<1e-9);
    }
    assert(voices==1);
    event_queue_clear();
    assert(track_load_from_code("const kb = await midikeys('tompouce-midi-loopback'); kb().s('saw')"));
    schedule_loaded(0);
    voices=0;
    for (QNode *node=qhead;node;node=node->next)
        if (!node->ev.control_only && !node->ev.eviction_only) voices++;
    assert(voices==0);
    event_queue_clear();
    if (loopback_sender) { snd_seq_close(loopback_sender); loopback_sender=NULL; }
    puts("midi keys commit: held notes voice once with channel attribution");
}

/* Full hardware loop for restore and reconnect: a duplex sender with a
   source port and a writable sink port. CCs cross the real worker into the
   sender file; deleting the source port marks it dead; recreating it
   resubscribes by client name and restores the CCs to the sink. Skipped
   gracefully without a sequencer. */
/* Collect controller triples for up to timeout_s; returns how many of the
   two wanted triples arrived (order-independent). */
static int drain_controllers(snd_seq_t *handle, int ch0, int cc0, int v0, int ch1, int cc1, int v1,
    double timeout_s) {
    int nfds = snd_seq_poll_descriptors_count(handle, POLLIN);
    struct pollfd fds[8];
    if (nfds > 8) nfds = 8;
    double end = monotonic() + timeout_s;
    int found0 = 0, found1 = 0;
    for (;;) {
        if (snd_seq_event_input_pending(handle, 0) > 0) {
            /* Drain ALSA's userspace buffer before polling its kernel fd. */
        } else if (nfds > 0) {
            snd_seq_poll_descriptors(handle, fds, (unsigned)nfds, POLLIN);
            if (poll(fds, (nfds_t)nfds, 50) <= 0) {
                if ((found0 && found1) || monotonic() >= end) return found0 + found1;
                continue;
            }
        } else if (monotonic() >= end) return found0 + found1;
        snd_seq_event_t *event = NULL;
        if (snd_seq_event_input(handle, &event) < 0 || !event) {
            if ((found0 && found1) || monotonic() >= end) return found0 + found1;
            continue;
        }
        if (event->type != SND_SEQ_EVENT_CONTROLLER) continue;
        int ch = event->data.control.channel, cc = (int)event->data.control.param,
            v = event->data.control.value;
        if (ch == ch0 && cc == cc0 && v == v0) found0 = 1;
        if (ch == ch1 && cc == cc1 && v == v1) found1 = 1;
        if (found0 && found1) return 2;
    }
}

static void test_midi_restore_loopback(void) {
    snd_seq_t *sender = NULL;
    if (snd_seq_open(&sender, "default", SND_SEQ_OPEN_DUPLEX, 0) < 0 || !sender) {
        puts("SKIP midi restore loopback: no ALSA sequencer");
        return;
    }
    snd_seq_set_client_name(sender, "tompouce-midi-restore");
    int sport = snd_seq_create_simple_port(sender, "src",
        SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    int sink = snd_seq_create_simple_port(sender, "sink",
        SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    if (sport < 0 || sink < 0) { snd_seq_close(sender); puts("SKIP midi restore loopback: no ports"); return; }
    assert(midi_open_input("tompouce-midi-restore", -1));
    snd_seq_event_t ev;
    snd_seq_ev_clear(&ev);
    snd_seq_ev_set_controller(&ev, 0, 21, 80);
    snd_seq_ev_set_source(&ev, sport);
    snd_seq_ev_set_subs(&ev);
    snd_seq_ev_set_direct(&ev);
    assert(snd_seq_event_output_direct(sender, &ev) >= 0);
    /* Back-to-back direct sends can drop sequencer events; pace them. */
    { struct timespec pause = {.tv_nsec = 100000000};
      nanosleep(&pause, NULL); }
    snd_seq_ev_clear(&ev);
    snd_seq_ev_set_controller(&ev, 1, 22, 100);
    snd_seq_ev_set_source(&ev, sport);
    snd_seq_ev_set_subs(&ev);
    snd_seq_ev_set_direct(&ev);
    assert(snd_seq_event_output_direct(sender, &ev) >= 0);
    double end = monotonic() + 5;
    while ((fabs(midi_cc_value(21, 0) - 80 / 127.0) >= 1e-12 ||
        fabs(midi_cc_value(22, 0) - 100 / 127.0) >= 1e-12) && monotonic() < end) {
        struct timespec pause = {.tv_nsec = 5000000};
        nanosleep(&pause, NULL);
    }
    assert(fabs(midi_cc_value(21, 0) - 80 / 127.0) < 1e-12);
    /* Persistence is written after the store update on the input path, so
       wait for the file to settle before asserting its exact contents. */
    double persisted = monotonic() + 5;
    int restored = 0;
    while ((restored = midi_state_load("tompouce-midi-restore")) != 4 && monotonic() < persisted) {
        struct timespec pause = {.tv_nsec = 5000000};
        nanosleep(&pause, NULL);
    }
    assert(restored == 4);
    /* A normal output subscriber must never receive another device's
       restored controls. Find only this test's engine through our source
       subscription, so a running user engine is never involved. */
    snd_seq_query_subscribe_t *query;
    snd_seq_query_subscribe_alloca(&query);
    snd_seq_addr_t root = {(unsigned)snd_seq_client_id(sender), (unsigned)sport};
    snd_seq_query_subscribe_set_root(query, &root);
    snd_seq_query_subscribe_set_type(query, SND_SEQ_QUERY_SUBS_READ);
    snd_seq_query_subscribe_set_index(query, 0);
    assert(snd_seq_query_port_subscribers(sender, query) >= 0);
    snd_seq_addr_t engine = *snd_seq_query_subscribe_get_addr(query);
    snd_seq_t *observer = NULL;
    assert(snd_seq_open(&observer, "default", SND_SEQ_OPEN_INPUT, SND_SEQ_NONBLOCK) >= 0);
    int observer_port = snd_seq_create_simple_port(observer, "unrelated output",
        SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE, SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    assert(observer_port >= 0);
    assert(snd_seq_connect_from(observer, observer_port, engine.client, engine.port) >= 0);
    assert(midi_restore_sender("tompouce-midi-restore") == 2);
    snd_seq_event_t *unexpected = NULL;
    assert(snd_seq_event_input(observer, &unexpected) == -EAGAIN);
    assert(drain_controllers(sender, 0, 21, 80, 1, 22, 100, 2) == 2);
    snd_seq_close(observer);
    /* Drop the source port: the announce path must mark the sender dead. */
    assert(snd_seq_delete_simple_port(sender, sport) >= 0);
    end = monotonic() + 5;
    int dead = 0;
    while (monotonic() < end) {
        if (!midi_input_live()) { dead = 1; break; }
        struct timespec pause = {.tv_nsec = 5000000};
        nanosleep(&pause, NULL);
    }
    assert(dead);
    /* Recreate under the same client name (possibly a new port number): the
       revive path resubscribes by name and restores both CCs to the sink. */
    sport = snd_seq_create_simple_port(sender, "src",
        SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    assert(sport >= 0);
    int got = drain_controllers(sender, 0, 21, 80, 1, 22, 100, 10);
    assert(got == 2);
    assert(midi_input_live());
    snd_seq_close(sender);
    puts("midi restore loopback: persist, disconnect, reconnect and CC restore ok");
}

/* Full hardware loop: a local ALSA sender feeds the real input thread and
   subscription path. Skipped gracefully without a sequencer. */
static void test_midi_loopback(void) {
    snd_seq_t *sender=NULL;
    if (snd_seq_open(&sender,"default",SND_SEQ_OPEN_OUTPUT,0)<0 || !sender) {
        puts("SKIP midi loopback: no ALSA sequencer");
        return;
    }
    snd_seq_set_client_name(sender,"tompouce-midi-loopback");
    int sport=snd_seq_create_simple_port(sender,"src",
        SND_SEQ_PORT_CAP_READ|SND_SEQ_PORT_CAP_SUBS_READ,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC|SND_SEQ_PORT_TYPE_APPLICATION);
    if (sport<0) { snd_seq_close(sender); puts("SKIP midi loopback: no sender port"); return; }
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    assert(track_load_from_code("const cc = await midin('tompouce-midi-loopback'); note(60)"));
    assert(midi_open_input("tompouce-midi-loopback",-1));

    assert(track_load_from_code(
        "const cc = await midin('tompouce-midi-loopback');"
        "const kb = await midikeys('tompouce-midi-loopback');"
        "stack(note(60).s('sine').lpf(cc(20).range(0,1000)), kb().s('saw'))"));
    schedule_loaded(2);
    assert(fabs(committed_lpf()-0)<1e-9);
    snd_seq_event_t ev;
    snd_seq_ev_clear(&ev);
    snd_seq_ev_set_controller(&ev,0,20,96);
    snd_seq_ev_set_source(&ev,sport);
    snd_seq_ev_set_subs(&ev);
    snd_seq_ev_set_direct(&ev);
    assert(snd_seq_event_output_direct(sender,&ev)>=0);
    double end=monotonic()+5;
    while (fabs(midi_cc_value(20,0)-96/127.0)>=1e-12 && monotonic()<end) {
        struct timespec pause={.tv_nsec=5000000}; nanosleep(&pause,NULL);
    }
    assert(fabs(midi_cc_value(20,0)-96/127.0)<1e-12);
    assert(fabs(midi_cc_value(20,1)-96/127.0)<1e-12);
    /* Deliver one buffered burst, then no further events: every CC must
       drain even when ALSA has already moved it out of the kernel fd. */
    for (int cc = 30; cc < 94; cc++) {
        snd_seq_ev_clear(&ev);
        snd_seq_ev_set_controller(&ev, 0, cc, cc);
        snd_seq_ev_set_source(&ev, sport);
        snd_seq_ev_set_subs(&ev);
        snd_seq_ev_set_direct(&ev);
        assert(snd_seq_event_output(sender, &ev) >= 0);
    }
    assert(snd_seq_drain_output(sender) >= 0);
    end = monotonic() + 2;
    while (fabs(midi_cc_value(93,1)-93/127.0)>=1e-12 && monotonic()<end) {
        struct timespec pause={.tv_nsec=5000000}; nanosleep(&pause,NULL);
    }
    for (int cc = 30; cc < 94; cc++) assert(fabs(midi_cc_value(cc,1)-cc/127.0)<1e-12);
    event_queue_clear();
    assert(track_load_from_code(
        "const cc = await midin('tompouce-midi-loopback');"
        "note(60).s('sine').lpf(cc(20).range(0,1000))"));
    schedule_loaded(1);
    assert(fabs(committed_lpf()-1000*96/127.0)<1e-6);
    snd_seq_ev_clear(&ev);
    snd_seq_ev_set_noteon(&ev,1,67,100);
    snd_seq_ev_set_source(&ev,sport);
    snd_seq_ev_set_subs(&ev);
    snd_seq_ev_set_direct(&ev);
    assert(snd_seq_event_output_direct(sender,&ev)>=0);
    end=monotonic()+5;
    int keys=0;
    MidiHeldKey held[64];
    while (monotonic()<end) {
        if (midi_take_keys(held,64,1e12)>0) { keys=1; break; }
        struct timespec pause={.tv_nsec=5000000}; nanosleep(&pause,NULL);
    }
    assert(keys && held[0].note==67 && held[0].chan==2 && fabs(held[0].vel-100/127.0)<1e-12);
    /* The sender stays open so later keyboard tests have a live device. */
    loopback_sender_ready=1;
    loopback_sender=sender;
    puts("midi loopback: CC and keyboard notes cross real ALSA ports");
}

/* Dominant MIDI extras: commit parsing, web-ordered validation with
   throw-abort parity, and control-only delivery without notes. */

typedef struct {
    int midi_only, chan, note, osc_only, csound_only;
    int has_cc, cc, ccv, has_prog, prog, has_bend, bend, has_touch, touch;
    int has_sysex, id_len, data_len;
    unsigned char id[3], data[8];
    char port[128];
    int cmd, cycle_start;
} MidiExtra;

static int collect_extras(MidiExtra *out, int capacity) {
    int count = 0;
    for (QNode *node = qhead; node && count < capacity; node = node->next) {
        if (node->ev.control_only || node->ev.eviction_only || !node->ev.midi_only) continue;
        MidiExtra e;
        memset(&e, 0, sizeof(e));
        e.midi_only = node->ev.midi_only; e.chan = node->ev.midi_chan; e.note = node->ev.midi_note;
        e.osc_only = node->ev.osc_only; e.csound_only = node->ev.csound_only;
        e.has_cc = node->ev.midi_has_cc; e.cc = node->ev.midi_cc; e.ccv = node->ev.midi_ccv;
        e.has_prog = node->ev.midi_has_prog; e.prog = node->ev.midi_prog;
        e.has_bend = node->ev.midi_has_bend; e.bend = node->ev.midi_bend;
        e.has_touch = node->ev.midi_has_touch; e.touch = node->ev.midi_touch;
        e.has_sysex = node->ev.midi_has_sysex;
        e.id_len = node->ev.midi_sysex_id_len; e.data_len = node->ev.midi_sysex_len;
        if (e.id_len > 3) e.id_len = 3;
        if (e.data_len > 8) e.data_len = 8;
        memcpy(e.id, node->ev.midi_sysex_id, (size_t)e.id_len);
        memcpy(e.data, node->ev.midi_sysex, (size_t)e.data_len);
        snprintf(e.port,sizeof(e.port),"%.127s",node->ev.midi_port);
        e.cmd = node->ev.midi_cmd; e.cycle_start = node->ev.midi_cycle_start;
        out[count++] = e;
    }
    return count;
}

static void test_midi_extras_commit(void) {
    MidiExtra extras[16];
    event_queue_clear(); audio_time = 0; audio_toggle_play(1);
    assert(prep_pool_start(0, 0));
    assert(track_load_from_code("note(60).ccn(74).ccv(0.5).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note == 60 && extras[0].has_cc && extras[0].cc == 74 && extras[0].ccv == 64);
    event_queue_clear();
    /* Control-only haps carry extras without a note, like the web output. */
    assert(track_load_from_code("ccn(74).ccv(0.5).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note < 0 && extras[0].has_cc && extras[0].ccv == 64);
    event_queue_clear();
    assert(track_load_from_code("note(60).progNum(10).midibend(0.25).miditouch(0.75).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].has_prog && extras[0].prog == 10);
    assert(extras[0].has_bend && extras[0].bend == 2047);
    assert(extras[0].has_touch && extras[0].touch == 95);
    event_queue_clear();
    assert(track_load_from_code("note(60).sysex([0x43, [0x79, 0x09]]).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].has_sysex && extras[0].id_len == 1 && extras[0].id[0] == 0x43);
    if (!(extras[0].data_len == 2 && extras[0].data[0] == 0x79 && extras[0].data[1] == 0x09))
        fprintf(stderr, "DBG strsysex data_len=%d d0=%d d1=%d\n",
            extras[0].data_len, extras[0].data[0], extras[0].data[1]);
    assert(extras[0].data_len == 2 && extras[0].data[0] == 0x79 && extras[0].data[1] == 0x09);
    event_queue_clear();
    /* Documented string form: hex tokens with a 0x prefix, ':' separated.
       The deployed REPL throws on these, so this is a bounded superset. */
    assert(track_load_from_code("note(60).sysexid(\"0x77\").sysexdata(\"0x01:0x02\").midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note == 60 && extras[0].has_sysex);
    assert(extras[0].id_len == 1 && extras[0].id[0] == 0x77);
    assert(extras[0].data_len == 2 && extras[0].data[0] == 1 && extras[0].data[1] == 2);
    event_queue_clear();
    assert(track_load_from_code("note(60).sysex([\"0x43\", \"0x79:0x09\"]).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].has_sysex && extras[0].id_len == 1 && extras[0].id[0] == 0x43);
    assert(extras[0].data_len == 2 && extras[0].data[0] == 0x79 && extras[0].data[1] == 0x09);
    event_queue_clear();
    /* Malformed strings are rejected; the note still commits. */
    const char *bad_sysex[] = {
        "note(60).sysexid(\"0x77\").sysexdata(\"256\").midi()",
        "note(60).sysexid(\"0x77\").sysexdata(\"0x100\").midi()",
        "note(60).sysexid(\"0x77\").sysexdata(\"0x\").midi()",
        "note(60).sysexid(\"0x77\").sysexdata(\"0x77:\").midi()",
        "note(60).sysexid(\"0x77\").sysexdata(\"zz\").midi()",
        "note(60).sysexid(\"0x77\").sysexdata(\"-1\").midi()",
        "note(60).sysexid(\"0x77\").sysexdata(\"\").midi()",
        "note(60).sysexid(\"0x1:0x2:0x3:0x4\").sysexdata(\"0x01\").midi()",
    };
    for (unsigned bad = 0; bad < sizeof(bad_sysex)/sizeof(*bad_sysex); bad++) {
        /* Mini-notation rejects a trailing separator or an empty string
           before evaluation; the rest reach the sysex parser. Both paths
           must refuse to send. */
        if (!track_load_from_code(bad_sysex[bad])) { event_queue_clear(); continue; }
        schedule_loaded(1);
        assert(collect_extras(extras, 16) == 1);
        assert(extras[0].note == 60 && !extras[0].has_sysex);
        event_queue_clear();
    }
    /* The data array bound is enforced for strings too (128 bytes here, and
       a 257-byte string is rejected outright). */
    {
        char long_data[2048];
        size_t used = (size_t)snprintf(long_data, sizeof(long_data),
            "note(60).sysexid(\"0x77\").sysexdata(\"");
        for (int i = 0; i < 257 && used + 6 < sizeof(long_data); i++)
            used += (size_t)snprintf(long_data + used, sizeof(long_data) - used, "%s0x01", i ? ":" : "");
        snprintf(long_data + used, sizeof(long_data) - used, "\").midi()");
        assert(track_load_from_code(long_data));
        schedule_loaded(1);
        assert(collect_extras(extras, 16) == 1);
        assert(extras[0].note == 60 && !extras[0].has_sysex);
    }
    event_queue_clear();
    /* Out-of-range program aborts later extras but keeps the note. */
    assert(track_load_from_code("note(60).progNum(200).ccn(74).ccv(0.5).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note == 60 && !extras[0].has_prog && !extras[0].has_cc);
    event_queue_clear();
    assert(track_load_from_code("note(60).ccn(74).ccv(64).midibend(0.5).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note == 60 && !extras[0].has_cc && !extras[0].has_bend);
    event_queue_clear();
    /* A lone CC number without a value sends nothing extra. */
    assert(track_load_from_code("note(60).ccn(74).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note == 60 && !extras[0].has_cc);
    event_queue_clear();
    /* Rests and drums with extras commit extras without notes. */
    assert(track_load_from_code("s('~').ccn(74).ccv(0.5).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note < 0 && extras[0].has_cc);
    event_queue_clear();
    assert(track_load_from_code("s('bd').ccn(20).ccv(0.5).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note < 0 && extras[0].has_cc && extras[0].cc == 20);
    event_queue_clear();
    assert(track_load_from_code("midicmd(\"stop\").midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note < 0 && extras[0].cmd == 4);
    event_queue_clear();
    /* Unknown transport commands are ignored like the web output. */
    assert(track_load_from_code("midicmd(\"bogus\").midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].cmd == 0);
    event_queue_clear();
    /* Port selection is carried per hap; unroutable names stay in the event
       and are dropped at send time like the web's missing-device branch. */
    assert(track_load_from_code("note(60).midiport(2).ccn(1).ccv(1).midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note == 60 && extras[0].has_cc);
    assert(!strcmp(extras[0].port, "#2"));
    event_queue_clear();
    assert(track_load_from_code("note(60).midiport('alpha').midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(!strcmp(extras[0].port, "alpha"));
    event_queue_clear();
    assert(track_load_from_code("note(60).midi('beta')"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(!strcmp(extras[0].port, "beta"));
    event_queue_clear();
    assert(track_load_from_code("note(60).midiport(\"no-such-port\").midi()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].note == 60 && !strcmp(extras[0].port, "no-such-port"));
    event_queue_clear();
    /* Patterned fan-out resolves per hap with cycle-start only on begin 0. */
    assert(track_load_from_code("note(\"60 62\").ccn(\"74 75\").ccv(\"0.5 0.25\").midi()"));
    schedule_loaded(2);
    assert(collect_extras(extras, 16) == 2);
    assert(extras[0].note == 60 && extras[0].has_cc && extras[0].cc == 74 && extras[0].ccv == 64);
    assert(extras[1].note == 62 && extras[1].has_cc && extras[1].cc == 75 && extras[1].ccv == 32);
    event_queue_clear();
    /* Extras combine with OSC; a failing Csound schedule still keeps MIDI. */
    assert(track_load_from_code("note(60).ccn(74).ccv(0.5).midi().osc()"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].midi_only && extras[0].osc_only && extras[0].has_cc);
    event_queue_clear();
    assert(track_load_from_code("note(60).ccn(3).ccv(0.25).midi().csound('MissingInstrXYZ')"));
    schedule_loaded(1);
    assert(collect_extras(extras, 16) == 1);
    assert(extras[0].midi_only && extras[0].has_cc && extras[0].cc == 3);
    event_queue_clear();
    puts("midi extras commit: values, rejections, abort order, control-only, combos ok");
}

/* Sender-level delivery: exact captured parameters and web send order. */
static void test_midi_extras_delivery(void) {
    midi_capture_enable(1);
    midi_cc(0, 74, 64);
    midi_program(1, 10);
    midi_bend(2, 2047);
    midi_touch(3, 95);
    unsigned char id[1] = {0x43}, data[2] = {0x79, 0x09};
    midi_sysex(id, 1, data, 2);
    midi_transport(1);
    midi_transport(4);
    MidiCaptured seen[16];
    unsigned total = midi_captured_all(seen, 16);
    assert(total == 7);
    assert(seen[0].kind == MIDI_CAP_CC && seen[0].chan == 0 && seen[0].d1 == 74 && seen[0].d2 == 64);
    assert(seen[1].kind == MIDI_CAP_PROG && seen[1].chan == 1 && seen[1].d1 == 10);
    assert(seen[2].kind == MIDI_CAP_BEND && seen[2].chan == 2 && seen[2].d1 == 2047);
    assert(seen[3].kind == MIDI_CAP_TOUCH && seen[3].chan == 3 && seen[3].d1 == 95);
    assert(seen[4].kind == MIDI_CAP_SYSEX && seen[4].d1 == 1 && seen[4].d2 == 2);
    assert(seen[4].sysex_len == 5 && seen[4].sysex[0] == 0xF0 && seen[4].sysex[1] == 0x43);
    assert(seen[4].sysex[2] == 0x79 && seen[4].sysex[3] == 0x09 && seen[4].sysex[4] == 0xF7);
    assert(seen[5].kind == MIDI_CAP_TRANSPORT && seen[5].d1 == 1);
    assert(seen[6].kind == MIDI_CAP_TRANSPORT && seen[6].d1 == 4);
    /* Out-of-range sends are dropped before capture. */
    midi_cc(0, 128, 64); midi_program(0, 200); midi_bend(0, 9000); midi_touch(0, 200);
    midi_transport(0); midi_transport(9);
    assert(midi_captured_all(seen, 16) == 7);
    midi_capture_enable(0);
    puts("midi extras delivery: captured parameters, framing, order, bounds ok");
}

/* The pinned Switch Angel external-device helper path: its `voc` register
   extension and `window.voc` helper send CC 34 through `.midi('tout')`.
   The native output has one broadcast port, so the named port is accepted
   for source compatibility and reaches every subscribed ALSA destination. */
static void switchangel_fixture(char *path, size_t size) {
    const char *root=getenv("XDG_CONFIG_HOME"); assert(root && *root);
    char config[512];
    assert(snprintf(config,sizeof(config),"%s/tompouce",root)>0);
    (void)mkdir(config,0700);
    assert(snprintf(path,size,"%s/prebake.strudel",config)>0);
    FILE *file=fopen(path,"wb"); assert(file);
    const char *source=
        "window.key_to_cc_value_for_autotune=function(key){\n"
        " const m=new Map([['f#',0],['g',.1],['g#',.2],['a',.3],['a#',.4],\n"
        "  ['b',.45],['c',.5],['c#',.6],['d',.7],['d#',.8],['e',.9],['f',.97]]);\n"
        " const k=String(key).toLowerCase();\n"
        " return m.has(k)?m.get(k):0;\n"
        "};\n"
        "window.toMajorKey=function(input){\n"
        " const N=['C','C#','D','D#','E','F','F#','G','G#','A','A#','B'];\n"
        " const off={major:0,minor:3,phrygian:3,locrian:1,pentatonic:0};\n"
        " const [root,scale='major']=Array.isArray(input)?input:[input,'major'];\n"
        " const i=N.indexOf(String(root).toUpperCase())??0;\n"
        " return N[(i+(off[String(scale).toLowerCase()]??0))%12];\n"
        "};\n"
        "window.voc=(key)=>{\n"
        " key=reify(key??window.SCALE);\n"
        " const value=key.withValue(v=>{\n"
        "  v=[v].flat(); const major=window.toMajorKey(v);\n"
        "  return window.key_to_cc_value_for_autotune(major);\n"
        " });\n"
        " return s('white').gain(0).ccn(34).ccv(value).midi('tout');\n"
        "};\n"
        "register('voc',(key,x)=>x.ccn(34)\n"
        " .ccv(window.key_to_cc_value_for_autotune(key)).midi('tout'));\n";
    assert(fwrite(source,1,strlen(source),file)==strlen(source));
    assert(fclose(file)==0);
}

/* Owned ALSA receiver subscribed to this process's single output port. */
static int switchangel_receiver(snd_seq_t **receiver, int *rport) {
    if (snd_seq_open(receiver,"default",SND_SEQ_OPEN_INPUT,SND_SEQ_NONBLOCK)<0) return 0;
    snd_seq_set_client_name(*receiver,"Midi-Bridge-tout-qa");
    *rport=snd_seq_create_simple_port(*receiver,"owned receiver",
        SND_SEQ_PORT_CAP_WRITE|SND_SEQ_PORT_CAP_SUBS_WRITE,SND_SEQ_PORT_TYPE_MIDI_GENERIC|SND_SEQ_PORT_TYPE_APPLICATION);
    if (*rport<0) return 0;
    int sender=-1,sender_port=-1;
    snd_seq_client_info_t *client; snd_seq_client_info_alloca(&client);
    snd_seq_client_info_set_client(client,-1);
    while (snd_seq_query_next_client(*receiver,client)>=0) {
        if (snd_seq_client_info_get_pid(client)!=(int)getpid() ||
            strcmp(snd_seq_client_info_get_name(client),"tompouce")) continue;
        snd_seq_port_info_t *info; snd_seq_port_info_alloca(&info);
        snd_seq_port_info_set_client(info,snd_seq_client_info_get_client(client));
        snd_seq_port_info_set_port(info,-1);
        while (snd_seq_query_next_port(*receiver,info)>=0)
            if (!strcmp(snd_seq_port_info_get_name(info),"out")) {
                sender=snd_seq_client_info_get_client(client);
                sender_port=snd_seq_port_info_get_port(info);
            }
    }
    return sender>=0 && snd_seq_connect_from(*receiver,*rport,sender,sender_port)>=0;
}

static void test_switchangel_external_device(void) {
    midi_init();
    if (!midi_ready()) { puts("SKIP Switch Angel external device: no ALSA sequencer"); return; }
    char path[900];
    switchangel_fixture(path,sizeof(path));
    snd_seq_t *receiver=NULL; int rport=-1;
    int connected=switchangel_receiver(&receiver,&rport);
    event_queue_clear(); audio_time=0; audio_toggle_play(1);
    assert(prep_pool_start(0,0));
    MidiExtra extras[8];
    midi_capture_enable(1);

    /* Register extension: note + CC, then a pitch-less CC-only hap. */
    assert(track_load_from_code("note(60).s('sine').voc('g')"));
    schedule_loaded(1);
    assert(collect_extras(extras,8)==1);
    assert(extras[0].note==60 && extras[0].has_cc && extras[0].cc==34 && extras[0].ccv==13);
    event_queue_clear();
    assert(track_load_from_code("voc('f#')"));
    schedule_loaded(1);
    assert(collect_extras(extras,8)==1);
    assert(extras[0].note<0 && extras[0].has_cc && extras[0].cc==34 && extras[0].ccv==0);
    event_queue_clear();

    /* window.voc uses the prebake's reify/withValue path and window.SCALE. */
    assert(track_load_from_code("window.SCALE='c';voc()"));
    schedule_loaded(1);
    assert(collect_extras(extras,8)==1);
    assert(extras[0].note<0 && extras[0].has_cc && extras[0].cc==34 && extras[0].ccv==64);
    event_queue_clear();
    assert(track_load_from_code("window.SCALE='a';voc()"));
    schedule_loaded(1);
    assert(collect_extras(extras,8)==1);
    assert(extras[0].cc==34 && extras[0].ccv==38);
    event_queue_clear();

    /* The accepted port name reaches the owned ALSA receiver. */
    MidiCaptured seen[32];
    if (connected) {
        event_queue_clear();
        audio_toggle_play(1);
        assert(track_load_from_code("note(64).s('sine').voc('g')"));
        schedule_loaded(1);
        scheduler_init();
        int got_cc=0, got_note=0;
        double deadline=monotonic()+5;
        while ((!got_cc || !got_note) && monotonic()<deadline) {
            pump_realtime(128);
            snd_seq_event_t *event=NULL;
            while (snd_seq_event_input(receiver,&event)>=0 && event) {
                if (event->type==SND_SEQ_EVENT_CONTROLLER &&
                    event->data.control.param==34 && event->data.control.value==13)
                    got_cc=1;
                if (event->type==SND_SEQ_EVENT_NOTEON && event->data.note.note==64)
                    got_note=1;
            }
        }
        unsigned total=midi_captured_all(seen,32);
        int captured=0;
        for (unsigned i=0;i<total;i++)
            if (seen[i].kind==MIDI_CAP_CC && seen[i].d1==34 && seen[i].d2==13)
                captured=1;
        assert(got_cc && got_note && captured);
        scheduler_shutdown();
        audio_toggle_play(0);
    } else {
        puts("SKIP Switch Angel receiver: owned output not connectable");
    }
    event_queue_clear();
    midi_capture_enable(0);
    if (receiver) snd_seq_close(receiver);
    audio_toggle_play(0);
    unlink(path);
    char config[512]; const char *root=getenv("XDG_CONFIG_HOME");
    assert(root && snprintf(config,sizeof(config),"%s/tompouce",root)>0);
    rmdir(config);
    puts("Switch Angel external device: CC 34 routing and owned ALSA delivery ok");
}

#ifdef __SANITIZE_ADDRESS__
/* ALSA keeps per-handle internals past snd_seq_close; suppress only those,
   never test-code allocations. */
const char *__lsan_default_suppressions(void) {
    return "leak:snd_seq_hw_open\n";
}
#endif

/* JSON has no integer booleans; test scripts pass 0/1 numbers for flags. */
static int json_flag(const cJSON *value) {
    return cJSON_IsTrue(value) ||
        (cJSON_IsNumber(value) && value->valuedouble != 0);
}

/* Reference mode for scripts/midi-input-reference-qa.mjs: stdin is a JSON
   array of input ops; stdout echoes one result object per op. Fully
   deterministic without hardware: injection writes the stores directly,
   audio_time is scripted, and state files stay under the script-owned
   XDG_CONFIG_HOME (this mode deliberately skips isolate_environment so the
   script can pre-seed state files). Refuses to run without XDG_CONFIG_HOME
   so manual invocations can never touch the real config tree. */
static int midi_input_reference_main(void) {
    log_console_stderr(0);
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (!xdg || !*xdg) {
        fprintf(stderr, "midi-input-reference requires XDG_CONFIG_HOME\n");
        return 1;
    }
    char *input = NULL;
    size_t cap = 0, len = 0;
    int chunk;
    while ((chunk = getchar()) != EOF && len + 1 < 1024 * 1024) {
        if (len + 1 >= cap) {
            size_t grown = cap ? cap * 2 : 65536;
            char *next = realloc(input, grown);
            if (!next) break;
            input = next; cap = grown;
        }
        input[len++] = (char)chunk;
    }
    if (!input) return 1;
    input[len] = 0;
    cJSON *ops = cJSON_Parse(input);
    free(input);
    if (!cJSON_IsArray(ops)) return 1;
    event_queue_clear();
    audio_time = 0; audio_toggle_play(1);
    cJSON *out = cJSON_CreateArray();
    const cJSON *op = NULL;
    cJSON_ArrayForEach(op, ops) {
        cJSON *entry = cJSON_CreateObject();
        const cJSON *kind = cJSON_GetObjectItemCaseSensitive(op, "op");
        const char *name = cJSON_IsString(kind) ? kind->valuestring : "";
        cJSON_AddStringToObject(entry, "op", name);
        if (!strcmp(name, "time")) {
            const cJSON *t = cJSON_GetObjectItemCaseSensitive(op, "t");
            audio_time = cJSON_IsNumber(t) ? t->valuedouble : 0;
            cJSON_AddNumberToObject(entry, "t", audio_time);
        } else if (!strcmp(name, "add_sender")) {
            const cJSON *client = cJSON_GetObjectItemCaseSensitive(op, "client");
            const cJSON *port = cJSON_GetObjectItemCaseSensitive(op, "port");
            const cJSON *sname = cJSON_GetObjectItemCaseSensitive(op, "name");
            const cJSON *named = cJSON_GetObjectItemCaseSensitive(op, "named");
            midi_test_add_sender(cJSON_IsNumber(client) ? client->valueint : -1,
                cJSON_IsNumber(port) ? port->valueint : 0,
                cJSON_IsString(sname) ? sname->valuestring : "",
                json_flag(named));
            cJSON_AddNumberToObject(entry, "ok", 1);
        } else if (!strcmp(name, "inject")) {
            const cJSON *client = cJSON_GetObjectItemCaseSensitive(op, "client");
            const cJSON *port = cJSON_GetObjectItemCaseSensitive(op, "port");
            const cJSON *type = cJSON_GetObjectItemCaseSensitive(op, "type");
            const cJSON *chan = cJSON_GetObjectItemCaseSensitive(op, "chan");
            const cJSON *p1 = cJSON_GetObjectItemCaseSensitive(op, "p1");
            const cJSON *p2 = cJSON_GetObjectItemCaseSensitive(op, "p2");
            int c = cJSON_IsNumber(client) ? client->valueint : -1;
            int args[4] = {cJSON_IsNumber(type) ? type->valueint : -1,
                cJSON_IsNumber(chan) ? chan->valueint : -1,
                cJSON_IsNumber(p1) ? p1->valueint : -1,
                cJSON_IsNumber(p2) ? p2->valueint : -1};
            if (c < 0) midi_test_inject(args[0], args[1], args[2], args[3]);
            else midi_test_inject_from(c,
                cJSON_IsNumber(port) ? port->valueint : 0, args[0], args[1], args[2], args[3]);
            cJSON_AddNumberToObject(entry, "ok", 1);
        } else if (!strcmp(name, "read")) {
            const cJSON *cc = cJSON_GetObjectItemCaseSensitive(op, "cc");
            const cJSON *chan = cJSON_GetObjectItemCaseSensitive(op, "chan");
            cJSON_AddNumberToObject(entry, "value",
                midi_cc_value(cJSON_IsNumber(cc) ? cc->valueint : -1,
                    cJSON_IsNumber(chan) ? chan->valueint : -99));
        } else if (!strcmp(name, "take") || !strcmp(name, "peek")) {
            MidiHeldKey keys[64];
            unsigned count = !strcmp(name, "take") ?
                midi_take_keys(keys, 64, 1e12) : midi_peek_keys(keys, 64);
            cJSON *list = cJSON_CreateArray();
            for (unsigned i = 0; i < count; i++) {
                cJSON *key = cJSON_CreateObject();
                cJSON_AddNumberToObject(key, "note", keys[i].note);
                cJSON_AddNumberToObject(key, "velocity", keys[i].vel);
                cJSON_AddNumberToObject(key, "midichan", keys[i].chan);
                cJSON_AddNumberToObject(key, "at", keys[i].at);
                cJSON_AddItemToArray(list, key);
            }
            cJSON_AddItemToObject(entry, "keys", list);
        } else if (!strcmp(name, "load")) {
            const cJSON *sname = cJSON_GetObjectItemCaseSensitive(op, "name");
            cJSON_AddNumberToObject(entry, "loaded",
                midi_state_load(cJSON_IsString(sname) ? sname->valuestring : ""));
        } else if (!strcmp(name, "open")) {
            const cJSON *sname = cJSON_GetObjectItemCaseSensitive(op, "name");
            cJSON_AddNumberToObject(entry, "open",
                midi_open_input(cJSON_IsString(sname) ? sname->valuestring : NULL, -1));
        } else if (!strcmp(name, "announce")) {
            const cJSON *added = cJSON_GetObjectItemCaseSensitive(op, "added");
            const cJSON *client = cJSON_GetObjectItemCaseSensitive(op, "client");
            const cJSON *port = cJSON_GetObjectItemCaseSensitive(op, "port");
            const cJSON *sname = cJSON_GetObjectItemCaseSensitive(op, "name");
            cJSON_AddNumberToObject(entry, "match",
                midi_test_announce(json_flag(added),
                    cJSON_IsNumber(client) ? client->valueint : -1,
                    cJSON_IsNumber(port) ? port->valueint : 0,
                    cJSON_IsString(sname) ? sname->valuestring : NULL));
        } else if (!strcmp(name, "alive")) {
            const cJSON *client = cJSON_GetObjectItemCaseSensitive(op, "client");
            const cJSON *port = cJSON_GetObjectItemCaseSensitive(op, "port");
            cJSON_AddNumberToObject(entry, "alive",
                midi_test_sender_alive(cJSON_IsNumber(client) ? client->valueint : -1,
                    cJSON_IsNumber(port) ? port->valueint : 0));
        } else if (!strcmp(name, "eval")) {
            const cJSON *code = cJSON_GetObjectItemCaseSensitive(op, "code");
            event_queue_clear();
            cJSON_AddNumberToObject(entry, "ok",
                cJSON_IsString(code) && track_load_from_code(code->valuestring));
            event_queue_clear();
        } else {
            cJSON_AddStringToObject(entry, "error", "unknown op");
        }
        cJSON_AddItemToArray(out, entry);
    }
    cJSON_Delete(ops);
    char *text = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (text) { printf("%s\n", text); free(text); }
    return 0;
}

/* Reference mode for scripts/midi-reference-qa.mjs: stdin is a JSON array
   of {name, code}; stdout is an array of {name, values, events} where
   values are the queried hap values (up to 8) and events are the committed
   dominant MIDI decisions. */
static int midi_reference_main(void) {
    log_console_stderr(0);
    isolate_environment();
    char *input = NULL;
    size_t cap = 0, len = 0;
    int chunk;
    while ((chunk = getchar()) != EOF && len + 1 < 1024 * 1024) {
        if (len + 1 >= cap) {
            size_t grown = cap ? cap * 2 : 65536;
            char *next = realloc(input, grown);
            if (!next) break;
            input = next; cap = grown;
        }
        input[len++] = (char)chunk;
    }
    if (!input) return 1;
    input[len] = 0;
    cJSON *cases = cJSON_Parse(input);
    free(input);
    if (!cJSON_IsArray(cases)) return 1;
    event_queue_clear(); audio_time = 0; audio_toggle_play(1);
    assert(prep_pool_start(0, 0));
    cJSON *out = cJSON_CreateArray();
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, cases) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(item, "code");
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "name", cJSON_IsString(name) ? name->valuestring : "");
        event_queue_clear();
        if (!cJSON_IsString(code) || !track_load_from_code(code->valuestring)) {
            cJSON_AddStringToObject(entry, "error", "load failed");
            cJSON_AddItemToArray(out, entry);
            continue;
        }
        cJSON *haps = javascript_query_audio(tracks[0].javascript, 0, 1, 0.5);
        cJSON *values = cJSON_CreateArray();
        if (cJSON_IsArray(haps)) {
            const cJSON *hap = NULL;
            int n = 0;
            cJSON_ArrayForEach(hap, haps) {
                if (n++ >= 8) break;
                const cJSON *begin = cJSON_GetObjectItemCaseSensitive(hap, "begin");
                const cJSON *end = cJSON_GetObjectItemCaseSensitive(hap, "end");
                const cJSON *value = cJSON_GetObjectItemCaseSensitive(hap, "value");
                cJSON *dump = cJSON_CreateObject();
                if (cJSON_IsNumber(begin)) cJSON_AddNumberToObject(dump, "begin", begin->valuedouble);
                if (cJSON_IsNumber(end)) cJSON_AddNumberToObject(dump, "end", end->valuedouble);
                cJSON_AddItemToObject(dump, "value", value ? cJSON_Duplicate(value, 1) : cJSON_CreateNull());
                cJSON_AddItemToArray(values, dump);
            }
        }
        cJSON_Delete(haps);
        cJSON_AddItemToObject(entry, "values", values);
        unsigned generation = event_queue_generation();
        js_audio_schedule(tracks[0].javascript, 0, 0, generation);
        for (int i = 0; i < 2000 && event_queue_depth() == 0; i++) {
            if (!prepare_queued_audio(0)) {
                struct timespec pause = {.tv_nsec = 1000000};
                nanosleep(&pause, NULL);
            }
        }
        cJSON *events = cJSON_CreateArray();
        midi_capture_enable(1);
        for (QNode *node = qhead; node; node = node->next) {
            if (node->ev.control_only || node->ev.eviction_only || !node->ev.midi_only) continue;
            dispatch_midi_event(&node->ev);
            cJSON *dump = cJSON_CreateObject();
            cJSON_AddNumberToObject(dump, "chan", node->ev.midi_chan);
            cJSON_AddNumberToObject(dump, "note", node->ev.midi_note);
            if (node->ev.midi_has_cc) {
                cJSON_AddNumberToObject(dump, "cc", node->ev.midi_cc);
                cJSON_AddNumberToObject(dump, "ccv", node->ev.midi_ccv);
            }
            if (node->ev.midi_has_prog) cJSON_AddNumberToObject(dump, "prog", node->ev.midi_prog);
            if (node->ev.midi_has_bend) cJSON_AddNumberToObject(dump, "bend", node->ev.midi_bend);
            if (node->ev.midi_has_touch) cJSON_AddNumberToObject(dump, "touch", node->ev.midi_touch);
            if (node->ev.midi_has_sysex) {
                cJSON *id = cJSON_CreateArray(), *data = cJSON_CreateArray();
                for (int i = 0; i < node->ev.midi_sysex_id_len; i++)
                    cJSON_AddItemToArray(id, cJSON_CreateNumber(node->ev.midi_sysex_id[i]));
                for (int i = 0; i < node->ev.midi_sysex_len; i++)
                    cJSON_AddItemToArray(data, cJSON_CreateNumber(node->ev.midi_sysex[i]));
                cJSON_AddItemToObject(dump, "sysex_id", id);
                cJSON_AddItemToObject(dump, "sysex", data);
            }
            if (node->ev.midi_cmd) cJSON_AddNumberToObject(dump, "cmd", node->ev.midi_cmd);
            if (node->ev.midi_cycle_start) cJSON_AddNumberToObject(dump, "cycle_start", 1);
            if (node->ev.osc_only) cJSON_AddNumberToObject(dump, "osc", 1);
            if (node->ev.csound_only) cJSON_AddNumberToObject(dump, "csound", 1);
            cJSON_AddItemToArray(events, dump);
        }
        cJSON_AddItemToObject(entry, "events", events);
        MidiCaptured captured[1024];
        unsigned count = midi_captured_all(captured, 1024);
        assert(count <= 1024);
        midi_capture_enable(0);
        cJSON *sends = cJSON_CreateArray(), *gates=cJSON_CreateArray();
        for (unsigned i = 0; i < count; i++) {
            MidiCaptured *msg = &captured[i];
            if (msg->kind==MIDI_CAP_NOTE_ON) cJSON_AddItemToArray(gates,cJSON_CreateNumber(msg->duration));
            unsigned char bytes[264]; int nbytes = 0;
            if (msg->kind == MIDI_CAP_NOTE_ON || msg->kind == MIDI_CAP_CC) {
                bytes[0] = (msg->kind == MIDI_CAP_NOTE_ON ? 0x90 : 0xB0) + msg->chan;
                bytes[1] = msg->d1; bytes[2] = msg->d2; nbytes = 3;
            } else if (msg->kind == MIDI_CAP_PROG || msg->kind == MIDI_CAP_TOUCH) {
                bytes[0] = (msg->kind == MIDI_CAP_PROG ? 0xC0 : 0xD0) + msg->chan;
                bytes[1] = msg->d1; nbytes = 2;
            } else if (msg->kind == MIDI_CAP_BEND) {
                int bend = msg->d1 + 8192;
                bytes[0] = 0xE0 + msg->chan; bytes[1] = bend & 127; bytes[2] = bend >> 7; nbytes = 3;
            } else if (msg->kind == MIDI_CAP_SYSEX) {
                nbytes = msg->sysex_len; memcpy(bytes, msg->sysex, (size_t)nbytes);
            } else if (msg->kind == MIDI_CAP_TRANSPORT) {
                const unsigned char commands[] = {0, 0xF8, 0xFA, 0xFB, 0xFC};
                bytes[0] = commands[msg->d1]; nbytes = 1;
            }
            if (!nbytes) continue;
            cJSON *message = cJSON_CreateArray();
            for (int byte = 0; byte < nbytes; byte++) cJSON_AddItemToArray(message, cJSON_CreateNumber(bytes[byte]));
            cJSON_AddItemToArray(sends, message);
        }
        cJSON_AddItemToObject(entry, "sends", sends);
        cJSON_AddItemToObject(entry,"gates",gates);
        cJSON_AddItemToArray(out, entry);
    }
    cJSON_Delete(cases);
    char *text = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    if (text) { printf("%s\n", text); free(text); }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--midi-reference")) return midi_reference_main();
    if (argc > 1 && !strcmp(argv[1], "--midi-input-reference")) return midi_input_reference_main();
    if (argc>1 && !strcmp(argv[1],"--csound-worker")) {
#ifdef TOMPOUCE_TEST_CSOUND_WORKER
        execl(TOMPOUCE_TEST_CSOUND_WORKER,"test_midi","--csound-worker",(char *)NULL); return 1;
#else
        return csound_worker_main();
#endif
    }
    log_console_stderr(0);
    isolate_environment();
    test_capture_concurrency();
    test_midi_input_stores();
    test_commit_routing();
    test_threaded_delivery();
    test_midi_input_js();
    test_midi_persist();
    test_midi_reconnect();
    test_midi_loopback();
    test_midi_keys_commit();
    test_midi_restore_loopback();
    test_midi_extras_commit();
    test_midi_extras_delivery();
    test_switchangel_external_device();
    test_short_gate_and_bounds();
    test_channel_note_off_loopback();
    test_external_message_breadth();
    test_midi_unconnected_output();
    test_note_off_under_load();
    event_queue_clear();
    midi_shutdown();
    puts("dominant MIDI routing holds without local voices; combined outputs stay independent");
    return 0;
}
