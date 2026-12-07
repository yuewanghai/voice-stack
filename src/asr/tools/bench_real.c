#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "qwen_asr.h"

static long t_press, t_started, t_first_text, t_final_text, t_release, t_finished;
static int started, finished, failed;
static long feed_us_total, feed_max_us, feed_calls;
static char final_text[4096];
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;

static long ms(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return ts.tv_sec*1000L+ts.tv_nsec/1000000L; }
static long us(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return ts.tv_sec*1000000L+ts.tv_nsec/1000L; }

static void on_event(void* ud, const QwenAsrEvent* e){
    (void)ud;
    pthread_mutex_lock(&mtx);
    switch(e->type){
    case QWEN_ASR_EVT_TASK_STARTED: started=1; if(!t_started) t_started=ms(); break;
    case QWEN_ASR_EVT_INTERMEDIATE:
    case QWEN_ASR_EVT_SENTENCE_FINAL:
        if(!t_first_text) t_first_text=ms();
        if(e->type==QWEN_ASR_EVT_SENTENCE_FINAL && !t_final_text) t_final_text=ms();
        if(e->type==QWEN_ASR_EVT_SENTENCE_FINAL && e->text){
            snprintf(final_text,sizeof(final_text),"%s",e->text);
        }
        break;
    case QWEN_ASR_EVT_TASK_FINISHED: finished=1; if(!t_finished) t_finished=ms(); break;
    case QWEN_ASR_EVT_TASK_FAILED: failed=1; finished=1; break;
    default: break;
    }
    pthread_mutex_unlock(&mtx);
}

int main(int argc,char**argv){
    const char* key=getenv("QWEN_ASR_API_KEY");
    if(!key){ fprintf(stderr,"no key\n"); return 2; }
    char cfg[2048];
    snprintf(cfg,sizeof(cfg),
      "{\"api_key\":\"%s\",\"endpoint\":\"wss://dashscope.aliyuncs.com/api-ws/v1/inference\","
      "\"intermediate_result_enabled\":true,\"audio_frame_ms\":128,\"prewarm_connection\":%s}",
      key, (getenv("PREWARM")&&!strcmp(getenv("PREWARM"),"1"))?"true":"false");
    QwenAsrSession* s=qwen_asr_session_new();
    if(qwen_asr_session_configure(s,cfg)!=0){ fprintf(stderr,"configure fail\n"); return 3; }
    qwen_asr_session_set_callback(s,on_event,NULL);
    if(getenv("PREWARM")&&!strcmp(getenv("PREWARM"),"1")) usleep(2000*1000);

    for(int ai=1;ai<argc;ai++){
        FILE* f=fopen(argv[ai],"rb"); if(!f) continue;
        fseek(f,0,SEEK_END); long sz=ftell(f); fseek(f,0,SEEK_SET);
        unsigned char* pcm=malloc(sz); fread(pcm,1,sz,f); fclose(f);
        long audio_ms=sz/32;

        pthread_mutex_lock(&mtx);
        t_press=ms(); t_started=t_first_text=t_final_text=t_release=t_finished=0;
        started=finished=failed=0; final_text[0]=0;
        feed_us_total=feed_max_us=feed_calls=0;
        pthread_mutex_unlock(&mtx);

        int rc=qwen_asr_session_start_task(s);
        if(rc!=0){ printf("{\"file\":\"%s\",\"rc\":%d}\n",argv[ai],rc); free(pcm); continue; }

        long chunk=1024; /* 32 ms @16k mono s16 */
        for(long off=0; off<sz; off+=chunk){
            long n=sz-off<chunk?sz-off:chunk;
            long t0=us();
            int fr=0;
            for(int k=0;k<200;k++){ fr=qwen_asr_session_feed_pcm_ex(s,pcm+off,(size_t)n,16000,1); if(fr==0||fr!=QWEN_ASR_ERR_QUEUE_FULL) break; usleep(1000); }
            long dt=us()-t0; feed_us_total+=dt; if(dt>feed_max_us) feed_max_us=dt; feed_calls++;
            usleep(32000);
        }
        long rel=ms();
        pthread_mutex_lock(&mtx); t_release=rel; pthread_mutex_unlock(&mtx);
        qwen_asr_session_flush_and_finish(s);

        long deadline=ms()+5000;
        while(ms()<deadline){
            pthread_mutex_lock(&mtx); int done=finished; pthread_mutex_unlock(&mtx);
            if(done) break;
            usleep(10000);
        }
        pthread_mutex_lock(&mtx);
        printf("{\"file\":\"%s\",\"audio_ms\":%ld,\"ftl_ms\":%ld,\"eul_ms\":%ld,\"wall_ms\":%ld,"
               "\"release_to_final_ms\":%ld,\"press_to_final_ms\":%ld,"
               "\"feed_avg_us\":%.1f,\"feed_max_us\":%ld,\"rtf_local\":%.5f,\"chars\":%zu,\"ok\":%d}\n",
               argv[ai],audio_ms,
               t_first_text? t_first_text-t_press:-1,
               t_finished? t_finished-t_release:-1,
               t_finished? t_finished-t_press:-1,
               t_final_text? t_final_text-t_release:-1,
               t_final_text? t_final_text-t_press:-1,
               feed_calls? (double)feed_us_total/feed_calls:0, feed_max_us,
               audio_ms? (double)feed_us_total/1000.0/audio_ms:0,
               strlen(final_text), finished&&!failed);
        pthread_mutex_unlock(&mtx);
        free(pcm);
        usleep(300000);
    }
    qwen_asr_session_free(s);
    return 0;
}
