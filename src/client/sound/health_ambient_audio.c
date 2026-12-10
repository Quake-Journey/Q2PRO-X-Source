/* Q2PRO-X: bounded local FLAC voices and independent music producers. */
#include "sound.h"
#include "../health_ambient.h"
#include "../online_music.h"
#include "../music_visualizer.h"
#if USE_AVCODEC
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <libavutil/time.h>
#include <pthread.h>
#include <stdatomic.h>

#define HA_VOICES 3
#define HA_RING 32768
#define HA_BLOCK 1024

typedef struct {
    FILE *file;
    int64_t base, length, pos;
    AVFormatContext *fmt;
    AVCodecContext *dec;
    AVIOContext *io;
    AVPacket *packet;
    AVFrame *frame;
    SwrContext *swr;
    int stream, rate, pcm_count, pcm_pos;
    bool draining;
    float pcm[32768 * 2];
} ha_decoder_t;

typedef struct {
    pthread_t thread;
    atomic_bool cancel, done, failed;
    atomic_uint read, write;
    float ring[HA_RING * 2];
    ha_decoder_t decoder;
    bool running;
    int track;
    float gain, from, to;
    unsigned ramp, ramp_total;
    float seconds;
} ha_voice_t;
static ha_voice_t voices[HA_VOICES];
static const char *tracks[]={"critical","panic","fear","tense","uneasy","calm","triumphant","heroic","divine"};
static bool failed[9];
static atomic_bool mixing;
/* Producer routing can change before the backend queue changes ownership. */
static atomic_bool mixed_output;
bool HA_MusicMixing(void) { return atomic_load(&mixed_output); }
static int desired=-1;
static float target_volume=.5f, fade_seconds=2.5f;
static float online_gain=1;
bool HA_OnlineSilent(void) { return mixing && online_gain<=0; }
static struct { float data[MAX_RAW_SAMPLES*2]; int count, frames_after_tail; bool paused; } bus[HA_BUS_COUNT];

static int ha_read(void *opaque, uint8_t *data, int size)
{
    ha_decoder_t *d=opaque;
    size=(int)min((int64_t)size,d->length-d->pos);
    if(size<=0) return AVERROR_EOF;
    size_t n=fread(data,1,size,d->file); d->pos+=n;
    return n?(int)n:AVERROR_EOF;
}
static int64_t ha_seek(void *opaque,int64_t off,int whence)
{
    ha_decoder_t *d=opaque;
    if(whence==AVSEEK_SIZE) return d->length;
    whence &= ~AVSEEK_FORCE;
    int64_t p=whence==SEEK_SET?off:whence==SEEK_CUR?d->pos+off:whence==SEEK_END?d->length+off:-1;
    if(p<0 || p>d->length || os_fseek(d->file,d->base+p,SEEK_SET)) return AVERROR(EINVAL);
    d->pos=p; return p;
}
static void ha_decoder_close(ha_decoder_t *d)
{
    av_frame_free(&d->frame); av_packet_free(&d->packet);
    swr_free(&d->swr); avcodec_free_context(&d->dec); avformat_close_input(&d->fmt);
    if(d->io) { av_freep(&d->io->buffer); avio_context_free(&d->io); }
    if(d->file) fclose(d->file);
    d->file=NULL;
}
static bool ha_open(ha_decoder_t *d)
{
    if(ha_seek(d,0,SEEK_SET)<0) return false;
    uint8_t *buffer=av_malloc(32768);
    if(!buffer) return false;
    d->io=avio_alloc_context(buffer,32768,0,d,ha_read,NULL,ha_seek);
    if(!d->io) { av_free(buffer);return false; }
    d->fmt=avformat_alloc_context(); if(!d->fmt)return false;
    d->fmt->pb=d->io; d->fmt->flags|=AVFMT_FLAG_CUSTOM_IO;
    if(avformat_open_input(&d->fmt,NULL,av_find_input_format("flac"),NULL)<0 ||
       avformat_find_stream_info(d->fmt,NULL)<0) return false;
    d->stream=av_find_best_stream(d->fmt,AVMEDIA_TYPE_AUDIO,-1,-1,NULL,0);
    if(d->stream<0) return false;
    AVCodecParameters *p=d->fmt->streams[d->stream]->codecpar;
    const AVCodec *codec=avcodec_find_decoder(p->codec_id);
    if(!codec)return false;
    d->dec=avcodec_alloc_context3(codec);
    if(!d->dec || avcodec_parameters_to_context(d->dec,p)<0 || avcodec_open2(d->dec,codec,NULL)<0)return false;
    AVChannelLayout stereo=AV_CHANNEL_LAYOUT_STEREO;
    if(d->dec->ch_layout.order==AV_CHANNEL_ORDER_UNSPEC)
        av_channel_layout_default(&d->dec->ch_layout,d->dec->ch_layout.nb_channels);
    if(swr_alloc_set_opts2(&d->swr,&stereo,AV_SAMPLE_FMT_FLT,d->rate,
        &d->dec->ch_layout,d->dec->sample_fmt,d->dec->sample_rate,0,NULL)<0 || swr_init(d->swr)<0)return false;
    d->frame=av_frame_alloc();d->packet=av_packet_alloc();
    return d->frame && d->packet;
}
/* Worker only. Runtime sample count comes from decoder EOF, not a manifest. */
static int ha_sample(ha_decoder_t *d,float *out)
{
    while(d->pcm_pos==d->pcm_count) {
        d->pcm_pos=d->pcm_count=0;
        uint8_t *dst=(uint8_t*)d->pcm;
        int ret=avcodec_receive_frame(d->dec,d->frame);
        if(ret==AVERROR_EOF) {
            int available=swr_convert(d->swr,&dst,32768,NULL,0);
            if(available<0)return -1;
            if(!available)return 0;
            d->pcm_count=available;break;
        }
        if(ret==AVERROR(EAGAIN)) {
            if(d->draining)return 0;
            ret=av_read_frame(d->fmt,d->packet);
            if(ret==AVERROR_EOF) { d->draining=true;ret=avcodec_send_packet(d->dec,NULL); }
            else if(ret<0)return -1;
            else {
                ret=d->packet->stream_index==d->stream ? avcodec_send_packet(d->dec,d->packet):0;
                av_packet_unref(d->packet);
            }
            if(ret<0 && ret!=AVERROR_EOF)return -1;
            continue;
        }
        if(ret<0)return -1;
        ret=swr_convert(d->swr,&dst,32768,(const uint8_t**)d->frame->extended_data,d->frame->nb_samples);
        av_frame_unref(d->frame);
        if(ret<0)return -1;
        d->pcm_count=ret;
    }
    out[0]=d->pcm[d->pcm_pos*2];out[1]=d->pcm[d->pcm_pos*2+1];d->pcm_pos++;
    return 1;
}
static bool ha_rewind(ha_decoder_t *d)
{
    if(av_seek_frame(d->fmt,d->stream,0,AVSEEK_FLAG_BACKWARD)<0)return false;
    avcodec_flush_buffers(d->dec);swr_close(d->swr);
    d->draining=false;d->pcm_count=d->pcm_pos=0;
    return swr_init(d->swr)>=0;
}
static bool ha_emit(ha_voice_t *v,const float *sample)
{
    unsigned w=atomic_load(&v->write);
    while(w-atomic_load(&v->read)>=HA_RING) {
        if(atomic_load(&v->cancel))return false;
        av_usleep(1000);
    }
    v->ring[(w%HA_RING)*2]=sample[0];v->ring[(w%HA_RING)*2+1]=sample[1];
    atomic_store(&v->write,w+1);
    return !atomic_load(&v->cancel);
}
/* Locate the audible opening from decoded PCM, not a fixed file duration.
 * A bounded worker-only probe skips quiet lead-in before an in-game crossfade. */
static bool ha_opening(ha_decoder_t *d,int *cue)
{
    double energy[120]={0},peak=0;int windows=0,window=max(1,d->rate/20);
    for(int w=0;w<120;w++) {
        double sum=0;int n=0;float x[2];int ret=1;
        for(;n<window;n++) {
            ret=ha_sample(d,x);if(ret<=0)break;
            sum+=(double)x[0]*x[0]+(double)x[1]*x[1];
        }
        if(ret<0)return false;
        if(n){energy[windows++]=sum/n;peak=max(peak,sum/n);}
        if(ret==0)break;
    }
    *cue=0;
    if(peak>1e-10)for(int w=0;w<windows;w++)if(energy[w]>=peak*.0625) {
        *cue=max(0,w-1)*window;break;
    }
    return ha_rewind(d);
}
static void *ha_worker(void *opaque)
{
    ha_voice_t *v=opaque;ha_decoder_t *d=&v->decoder;
    float *tail=NULL,*head=NULL; bool ok=ha_open(d);
    int cap=max(2,(int)(d->rate*v->seconds)), head_count=0;
    if(ok) { tail=av_malloc_array(cap*2,sizeof(float));head=av_malloc_array(cap*2,sizeof(float));ok=tail && head; }
    int cue=0; if(ok)ok=ha_opening(d,&cue);
    int skip=cue;bool first_loop=true;
    while(ok && !atomic_load(&v->cancel)) {
        int count=0,first=0,ret=1;int64_t total=skip-cue;float sample[2];
        for(int i=0;i<skip && (ret=ha_sample(d,sample))>0;i++) {}
        while(ret>0 && !atomic_load(&v->cancel)) {
            ret=ha_sample(d,sample);if(ret<=0)break;
            total++;
            if(first_loop && head_count<cap) {
                head[head_count*2]=sample[0];head[head_count*2+1]=sample[1];head_count++;
            }
            if(count==cap) {
                if(!ha_emit(v,tail+first*2))break;
                first=(first+1)%cap;count--;
            }
            int at=(first+count)%cap;tail[at*2]=sample[0];tail[at*2+1]=sample[1];count++;
        }
        if(atomic_load(&v->cancel))break;
        if(ret<0 || total<4 || !head_count) { ok=false;break; }
        int overlap=min(count,min(head_count,(int)min(total/2,cap)));
        for(int i=0;i<count;i++) {
            float *a=tail+((first+i)%cap)*2;
            sample[0]=a[0];sample[1]=a[1];
            if(i>=count-overlap) {
                int j=i-(count-overlap);
                float t=(j+1.0f)/overlap; t=t*t*(3-2*t);
                sample[0]=a[0]*(1-t)+head[j*2]*t;
                sample[1]=a[1]*(1-t)+head[j*2+1]*t;
            }
            if(!ha_emit(v,sample))break;
        }
        skip=cue+overlap;first_loop=false;
        if(!ha_rewind(d))ok=false;
    }
    av_free(tail);av_free(head);ha_decoder_close(d);
    atomic_store(&v->failed,!ok);atomic_store(&v->done,true);return NULL;
}
static void ha_ramp(ha_voice_t *v,float target,int samples)
{
    if(v->to==target) {
        if(target==0 && v->gain==0)v->ramp_total=1;
        return;
    }
    v->from=v->gain;v->to=target;v->ramp=0;v->ramp_total=max(samples,1);
}
void HA_AudioTarget(int target,float gain,float seconds)
{
    desired=target;target_volume=gain;fade_seconds=seconds;
}
static bool ha_any(void)
{
    for(int i=0;i<HA_VOICES;i++)if(voices[i].running)return true;
    return false;
}
int HA_MusicNeed(int b)
{
    if(!s_api)return 0;
    if(!mixing)return s_api->need_raw_samples();
    if(bus[b].paused)return 0;
    if(b==HA_BUS_ONLINE && online_gain<=0 && HealthAmbient_InhibitOnline() && !OnlineMusic_ExplicitPlaybackActive())return 0;
    return max(0,min(MAX_RAW_SAMPLES,S_GetSampleRate()/10)-bus[b].count);
}
int HA_MusicHave(int b)
{
    if (!s_api)
        return 0;
    int delay = s_api->raw_playback_delay ? s_api->raw_playback_delay() : s_api->have_raw_samples();
    return mixing ? bus[b].count + max(0, delay - bus[b].frames_after_tail) : delay;
}
bool HA_MusicRaw(int b,int samples,int rate,int width,int channels,const void *data,float volume)
{
    if(!s_api)return false;
    if(!mixing) {
        bool ok = s_api->raw_samples(samples,rate,width,channels,data,volume);
        if(ok && b==HA_BUS_ONLINE) MusicViz_Submit(samples,rate,width,channels,data,volume);
        return ok;
    }
    if(samples<0 || samples>MAX_RAW_SAMPLES-bus[b].count || rate!=S_GetSampleRate() || channels!=2)return false;
    float *dst=bus[b].data+bus[b].count*2;
    for(int i=0;i<samples*2;i++)dst[i]=(width==4?((const float*)data)[i]:((const int16_t*)data)[i]/32768.f)*volume;
    bus[b].count+=samples;return true;
}
void HA_MusicDrop(int b)
{
    if(b==HA_BUS_ONLINE) MusicViz_Reset();
    bus[b].count=0;
    bus[b].frames_after_tail=INT_MAX;
    if(!mixing && s_api)s_api->drop_raw_samples();
}
void HA_MusicPause(int b,bool paused)
{
    bus[b].paused=paused;
    if(!mixing)S_PauseRawSamples(paused);
}
void HealthAmbient_Pump(void)
{
    if(!s_api)return;
    /* The existing intro/online transition exclusively owns its fade and
     * backend queue. Start adaptive playback only after its consumer finishes. */
    if(!mixing && (S_Q2PX_MapLoadFadeActive() || CL_StartupIntro_IsActive()))return;
    int rate=S_GetSampleRate();if(rate<=0)return;
    int ramp=(int)(rate*fade_seconds);
    bool wanted=desired>=0 && target_volume>0;
    if(HealthAmbient_InhibitOnline() || wanted || ha_any()) {
        if(!mixing)S_PauseRawSamples(false);
        mixing=true;
    }
    for(int i=0;i<HA_VOICES;i++) {
        ha_voice_t *v=&voices[i];
        if(v->running && atomic_load(&v->done)) {
            pthread_join(v->thread,NULL);
            if(atomic_load(&v->failed)) { failed[v->track]=true;Com_WPrintf("Health ambient: cannot decode %s.flac\n",tracks[v->track]); }
            memset(v,0,sizeof(*v));
        }
    }
    int current=-1,free_slot=-1,quiet=-1;
    for(int i=0;i<HA_VOICES;i++) {
        ha_voice_t *v=&voices[i];
        if(!v->running) {free_slot=i;continue;}
        if(v->track==desired && !atomic_load(&v->cancel))current=i;
        if(quiet<0 || v->gain<voices[quiet].gain)quiet=i;
    }
    if(wanted && current<0 && !failed[desired]) {
        if(free_slot>=0) {
            ha_voice_t *v=&voices[free_slot];
            memset(v,0,sizeof(*v));v->track=desired;v->seconds=fade_seconds;v->decoder.rate=rate;
            v->decoder.file=FS_OpenWorkerRead(va("music/q2prox/health_ambient/ha_%s.flac",tracks[desired]),&v->decoder.base,&v->decoder.length);
            if(!v->decoder.file) { failed[desired]=true;Com_WPrintf("Health ambient: missing %s.flac\n",tracks[desired]); }
            else if(pthread_create(&v->thread,NULL,ha_worker,v)) { fclose(v->decoder.file);v->decoder.file=NULL;failed[desired]=true; }
            else {v->running=true;current=free_slot;}
        } else if(quiet>=0)ha_ramp(&voices[quiet],0,rate/20);
    }
    bool ready=current>=0 && atomic_load(&voices[current].write)-atomic_load(&voices[current].read)
        >= (unsigned)(voices[current].gain>0?1:max(1,rate/10));
    for(int i=0;i<HA_VOICES;i++)if(voices[i].running) {
        ha_voice_t *v=&voices[i];
        /* Keep a valid old loop while a new target is loading or missing. */
        if(!wanted || ready || (wanted && current<0 && free_slot<0 && i==quiet))
            ha_ramp(v,wanted && ready && i==current?target_volume:0,
                    wanted && current<0 && i==quiet?rate/20:ramp);
        else if(i!=current) {
            /* A newer target may still be decoding while the old crossfade
             * was already fading out. Hold audible voices until it is ready. */
            v->from=v->to=v->gain;v->ramp=v->ramp_total=0;
        }
    }
    if(!mixing)return;
    if(!mixed_output) {
        /* Existing samples still carry the legacy source volume and map fade.
         * Never restore global gain or set volume=1 while they remain queued. */
        if(s_api->have_raw_samples()>0)return;
        mixed_output=true;
        S_Q2PX_MapLoadFadeApply();
    }
    int need=min(s_api->need_raw_samples(),max(0,rate/10-s_api->have_raw_samples()));
    while(need>0) {
        int n=min(need,HA_BLOCK);float output[HA_BLOCK*2]={0}, online[HA_BLOCK*2]={0};bool audio=false;
        float online_target=HealthAmbient_InhibitOnline() && !OnlineMusic_ExplicitPlaybackActive()?0:1;
        for(int j=0;j<n;j++) {
            float delta=1.f/max(ramp,1);
            online_gain=online_target<online_gain?max(online_target,online_gain-delta):min(online_target,online_gain+delta);
            float ambient[2]={0},sum=0;
            for(int i=0;i<HA_VOICES;i++) {
                ha_voice_t *v=&voices[i];if(!v->running)continue;
                if(v->ramp<v->ramp_total) {
                    float t=(float)++v->ramp/v->ramp_total;t=t*t*(3-2*t);
                    v->gain=sqrtf(max(0.f,v->from*v->from+(v->to*v->to-v->from*v->from)*t));
                }
                unsigned rd=atomic_load(&v->read),wr=atomic_load(&v->write);
                if(rd!=wr) {
                    ambient[0]+=v->ring[(rd%HA_RING)*2]*v->gain;
                    ambient[1]+=v->ring[(rd%HA_RING)*2+1]*v->gain;
                    atomic_store(&v->read,rd+1);sum+=v->gain*v->gain;audio=true;
                }
                if(v->to==0 && v->gain==0 && v->ramp_total)atomic_store(&v->cancel,true);
            }
            float norm=max(1.f,sqrtf(sum)/max(target_volume,.001f));
            output[j*2]=ambient[0]/norm;output[j*2+1]=ambient[1]/norm;
            for(int b=0;b<HA_BUS_COUNT;b++)if(!bus[b].paused && j<bus[b].count) {
                float gain=(b==HA_BUS_ONLINE?online_gain:1)*S_Q2PX_MapLoadFadeGain();
                if(b==HA_BUS_ONLINE) {
                    online[j*2]=bus[b].data[j*2]*gain;
                    online[j*2+1]=bus[b].data[j*2+1]*gain;
                }
                output[j*2]+=bus[b].data[j*2]*gain;output[j*2+1]+=bus[b].data[j*2+1]*gain;audio=true;
            }
        }
        if(!audio)break;
        bool submitted;
        if(s_supports_float)submitted=s_api->raw_samples(n,rate,4,2,output,1);
        else {
            int16_t pcm[HA_BLOCK*2];
            for(int j=0;j<n*2;j++)pcm[j]=(int16_t)(Q_clipf(output[j],-1,1)*32767);
            submitted=s_api->raw_samples(n,rate,2,2,pcm,1);
        }
        if (!submitted)
            break;
        for (int b = 0; b < HA_BUS_COUNT; b++) {
            int taken = bus[b].paused ? 0 : min(n, bus[b].count);
            if (taken) {
                bus[b].count -= taken;
                memmove(bus[b].data, bus[b].data + taken * 2, bus[b].count * 2 * sizeof(float));
                bus[b].frames_after_tail = n - taken;
            } else {
                bus[b].frames_after_tail = min(bus[b].frames_after_tail, INT_MAX - n) + n;
            }
        }
        MusicViz_Submit(n,rate,4,2,online,1);
        need-=n;
    }
    if(!HealthAmbient_InhibitOnline() && !ha_any() && !bus[0].count && !bus[1].count && !s_api->have_raw_samples()) {
        mixed_output=false;mixing=false;S_PauseRawSamples(bus[HA_BUS_OGG].paused);memset(failed,0,sizeof(failed));
    }
}
void HealthAmbient_SoundShutdown(void)
{
    MusicViz_Shutdown();
    for(int i=0;i<HA_VOICES;i++)if(voices[i].running)atomic_store(&voices[i].cancel,true);
    for(int i=0;i<HA_VOICES;i++)if(voices[i].running)pthread_join(voices[i].thread,NULL);
    memset(voices,0,sizeof(voices));memset(bus,0,sizeof(bus));memset(failed,0,sizeof(failed));
    mixed_output=false;mixing=false;online_gain=1;
}
#else
void HA_MusicPause(int b,bool paused) {(void)b;S_PauseRawSamples(paused);}
bool HA_MusicMixing(void) { return false; }
bool HA_OnlineSilent(void) { return true; }
void HA_AudioTarget(int target,float gain,float seconds) {(void)target;(void)gain;(void)seconds;}
void HealthAmbient_Pump(void) {}
void HealthAmbient_SoundShutdown(void) {}
int HA_MusicNeed(int b) {(void)b;return s_api?s_api->need_raw_samples():0;}
int HA_MusicHave(int b) {(void)b;return !s_api?0:s_api->raw_playback_delay?s_api->raw_playback_delay():s_api->have_raw_samples();}
void HA_MusicDrop(int b) {(void)b;if(s_api)s_api->drop_raw_samples();}
bool HA_MusicRaw(int b,int n,int r,int w,int c,const void*d,float v) {(void)b;return s_api&&s_api->raw_samples(n,r,w,c,d,v);}
#endif
