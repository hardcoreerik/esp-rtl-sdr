#include "esp_rtl_sdr_acquisition.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tone_score.h"
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

extern bool bench_enable_power(void);
static uint8_t iq[32768];
static bool run_started;
static unsigned grace_ms, guard_us;
#if CONFIG_ESP_RTL_SDR_P1
#include "esp_rtl_sdr_p1.h"
#include "esp_heap_caps.h"
static bool p1_engine, p1_diag, p1_prepared;
static uint32_t p1_a,p1_b;
static rtl_p1_stats_t p1_last;

static void print_p1(void)
{
    printf("BENCH EP0 attempts=%" PRIu64 " kept=%u programs=%u submissions=%u waits=%u plan_hits=%u plans_bytes=%u handle_bytes=%u seq=%u completed=%u result=%u waiter_us=%" PRId64 "\n",
        p1_last.attempts,(unsigned)p1_last.kept,(unsigned)p1_last.programs,(unsigned)p1_last.submissions,
        (unsigned)p1_last.waits,(unsigned)p1_last.plan_hits,(unsigned)p1_last.plans_bytes,(unsigned)p1_last.handle_bytes,
        (unsigned)p1_last.sequence,(unsigned)p1_last.completed,(unsigned)p1_last.result,p1_last.waiter_us);
}

static bool capture_p1(esp_rtl_sdr_handle_t h)
{
    if (rtl_p1_stats(h,&p1_last,false)!=ESP_OK) return false;
    if (!p1_diag) return true;
    print_p1();
    for (uint64_t i=p1_last.attempts-p1_last.kept;i<p1_last.attempts;++i) {
        rtl_ep0_trace_t t;
        if (rtl_p1_trace(h,i,&t)!=ESP_OK) return false;
        printf("BENCH OP n=%" PRIu64 " seq=%u op=%u attempt=%u setup=%02x/%02x/%04x/%04x/%04x data=",
            i,(unsigned)t.sequence,t.operation,t.attempt,t.type,t.request,t.value,t.index,t.length);
        for (unsigned j=0;j<sizeof(t.payload) && j<t.length;++j) printf("%02x",t.payload[j]);
        printf(" prep=%" PRId64 " submit=%" PRId64 " submitted=%" PRId64 " cb=%" PRId64 " retire=%" PRId64 " dispatch=%" PRId64 " usb=%d result=%d\n",
            t.prepare,t.submit,t.submitted,t.callback,t.retire,t.dispatch,(int)t.usb_status,(int)t.result);
    }
    return true;
}
#endif

static void run(unsigned rate, unsigned size, unsigned count, unsigned fa, unsigned fb,
                unsigned hops, int oa, int ob, bool rf)
{
    uint32_t a=0,b=0;
    if (!esp_rtl_sdr_is_rate_supported(rate) || size<512 || size>sizeof(iq) || size%512 || count<2 || count>8 ||
        hops==0 || hops>10000 || !esp_rtl_sdr_normalize_frequency(fa,&a) ||
        !esp_rtl_sdr_normalize_frequency(fb,&b) || a==b ||
        (rf && (fabs((double)oa)>=rate/2.0 || fabs((double)ob)>=rate/2.0 ||
                fabs((double)oa)<2.0*rate/(size/2) || fabs((double)ob)<2.0*rate/(size/2) ||
                fabs((double)oa-ob)<2.0*rate/(size/2)))) {
        puts("BENCH ERROR invalid arguments"); return;
    }
    if (run_started) { puts("BENCH ERROR one install per boot; reset before next RUN"); return; }
    run_started=true;
    esp_rtl_sdr_config_t cfg; esp_rtl_sdr_config_default(&cfg);
    cfg.delivery_mode=ESP_RTL_SDR_DELIVERY_READ;
    cfg.transfer_bytes=size; cfg.transfer_count=count;
    cfg.retune_drain_grace_ms=grace_ms;
    cfg.pull_ring_bytes=0;
    esp_rtl_sdr_handle_t h=NULL;
    unsigned completed=0, failures=0;
    printf("BENCH BEGIN rate=%u bytes=%u count=%u fa=%" PRIu32 " fb=%" PRIu32 " hops=%u rf=%d oa=%d ob=%d grace_ms=%u guard_us=%u\n",rate,size,count,a,b,hops,rf,oa,ob,grace_ms,guard_us);
    esp_err_t e=esp_rtl_sdr_install(&cfg,&h);
    if (e!=ESP_OK) { printf("BENCH ERROR install=%d\n",(int)e); failures++; goto done; }
#if CONFIG_ESP_RTL_SDR_P1
    e=rtl_p1_configure(h,p1_engine,p1_diag);
    if (e!=ESP_OK) { printf("BENCH ERROR EP0 configure=%d\n",(int)e); failures++; goto cleanup; }
    printf("BENCH MODE executor=%s prepared=%d diag=%d\n",p1_engine?"PROGRAM":"SYNC",p1_prepared,p1_diag);
#endif
    esp_rtl_sdr_acquisition_config_t acq; esp_rtl_sdr_acquisition_config_default(&acq);
    acq.enabled=true; acq.quality_stride_pairs=0; acq.settling_guard_us=guard_us;
    e=esp_rtl_sdr_configure_acquisition(h,&acq);
    if (e!=ESP_OK) { printf("BENCH ERROR configure=%d\n",(int)e); failures++; goto cleanup; }
    vTaskDelay(pdMS_TO_TICKS(3000));
    e=esp_rtl_sdr_start_hz(h,a,rate);
    if (e!=ESP_OK) { printf("BENCH ERROR start=%d\n",(int)e); failures++; goto cleanup; }
    esp_rtl_sdr_identity_t id; esp_rtl_sdr_identity_default(&id);
    if (esp_rtl_sdr_get_identity(h,&id)==ESP_OK)
        printf("BENCH DEVICE profile=%s usb=%s\n",esp_rtl_sdr_profile_to_name(id.profile),id.usb_path);
    uint64_t epoch=0, generation=0;
    int64_t deadline=esp_timer_get_time()+3000000;
    while (esp_timer_get_time()<deadline) {
        esp_rtl_sdr_sample_meta_t m; esp_rtl_sdr_sample_meta_default(&m);
        size_t n=0;
        e=esp_rtl_sdr_read_ex(h,iq,size,50,&n,&m);
        if (e==ESP_OK && n && m.center_frequency_hz==a && m.sample_count==n/2) { epoch=m.epoch; generation=m.tuning_generation; break; }
        if (e!=ESP_OK && e!=ESP_RTL_SDR_ERR_TIMEOUT) break;
    }
    if (!epoch) { puts("BENCH ERROR no initial epoch"); failures++; goto cleanup; }
#if CONFIG_ESP_RTL_SDR_P1
    if (p1_prepared) {
        if (a!=p1_a || b!=p1_b) { puts("BENCH ERROR prepared pair differs from RUN"); failures++; goto cleanup; }
        e=rtl_p1_prepare(h,0,a);
        if (e==ESP_OK) e=rtl_p1_prepare(h,1,b);
        if (e!=ESP_OK) { printf("BENCH ERROR prepare=%d\n",(int)e); failures++; goto cleanup; }
    }
    if (rtl_p1_stats(h,&p1_last,true)!=ESP_OK) { failures++; goto cleanup; }
#endif
    for (unsigned hop=0;hop<hops;hop++) {
        const uint32_t target=hop%2?a:b;
        const int expected=hop%2?oa:ob, other=hop%2?ob:oa;
        const int64_t start=esp_timer_get_time();
#if CONFIG_ESP_RTL_SDR_P1
        if (p1_prepared) e=rtl_p1_execute(h,hop%2 ? 0 : 1);
        else
#endif
        e=esp_rtl_sdr_retune_hz(h,target);
        const int64_t returned=esp_timer_get_time();
        int64_t first=-1, witness=-1, guard=-1, guarded_rf=-1;
        esp_rtl_sdr_retune_timing_t timing={0};
        unsigned stale=0, invalid=0, recovery_blocks=0;
        double score=0, rival=0, guarded_score=0, guarded_rival=0;
        uint64_t next_epoch=0, next_generation=0, recovery_epoch=0;
        deadline=returned+2000000;
        while (e==ESP_OK && esp_timer_get_time()<deadline) {
            esp_rtl_sdr_sample_meta_t m; esp_rtl_sdr_sample_meta_default(&m);
            size_t n=0;
            esp_err_t re=esp_rtl_sdr_read_ex(h,iq,size,50,&n,&m);
            const int64_t observed=esp_timer_get_time();
            if (re==ESP_RTL_SDR_ERR_TIMEOUT) continue;
            if (re!=ESP_OK) { e=re; break; }
            if (m.epoch<=epoch) { stale++; continue; }
            // USB recovery can open an epoch on the previous channel before the queued hop.
            if (m.tuning_generation==generation && m.center_frequency_hz==(hop%2?b:a) &&
                ((m.flags & ESP_RTL_SDR_ACQ_RECOVERY) || m.epoch==recovery_epoch) &&
                !(m.flags & (ESP_RTL_SDR_ACQ_CONTROL_FAILED|ESP_RTL_SDR_ACQ_DISCONNECTED))) {
                recovery_epoch=m.epoch;
                recovery_blocks++;
                continue;
            }
            if (m.center_frequency_hz!=target || m.tuning_generation!=generation+1 || !n || n%2 || m.sample_count!=n/2 ||
                (m.flags & (ESP_RTL_SDR_ACQ_CONTROL_FAILED|ESP_RTL_SDR_ACQ_USB_ERROR|ESP_RTL_SDR_ACQ_DISCONNECTED))) {
                invalid++; continue;
            }
            next_epoch=m.epoch; next_generation=m.tuning_generation;
            if (first<0) { first=observed-start; timing=m.retune_timing; }
            if (guard_us && (m.flags & ESP_RTL_SDR_ACQ_GUARD_PASSED) && guard<0) {
                if (!(m.flags & ESP_RTL_SDR_ACQ_FIRST_GUARD_PASSED)) { invalid++; break; }
                guard=observed-start;
            }
            if (!rf && (!guard_us || guard>=0)) break;
            if (!rf) continue;
            if (n/2<32 || !m.programmed_rate_sps) continue;
            score=tone_score(iq,n/2,expected,m.programmed_rate_sps);
            rival=tone_score(iq,n/2,other,m.programmed_rate_sps);
            if (score>=0.6 && score>=4*rival) {
                const int64_t w_us=esp_timer_get_time()-start;
                if (witness<0) witness=w_us;
                if ((!guard_us || (m.flags & ESP_RTL_SDR_ACQ_GUARD_PASSED)) && guarded_rf<0) {
                    guarded_rf=w_us;
                    guarded_score=score;
                    guarded_rival=rival;
                }
            }
            if (witness>=0 && (!guard_us || (guard>=0 && guarded_rf>=0))) break;
        }
        bool timing_ok=timing.apply_started_us>=start && timing.transfers_drained_us>=timing.apply_started_us &&
            timing.tuner_done_us>=timing.transfers_drained_us && timing.frontend_done_us>=timing.tuner_done_us &&
            timing.fifo_done_us>=timing.frontend_done_us && timing.resume_requested_us>=timing.fifo_done_us &&
            timing.first_observed_us>=timing.resume_requested_us;
        bool ok=e==ESP_OK && first>=0 && invalid==0 && timing_ok && (!guard_us || guard>=0) && (!rf || (witness>=0 && (!guard_us || guarded_rf>=0)));
        printf("BENCH HOP i=%u target=%" PRIu32 " epoch=%" PRIu64 " control_us=%" PRId64 " metadata_us=%" PRId64 " rf_us=%" PRId64 " guard_passed_us=%" PRId64 " generation=%" PRIu64 " stale=%u invalid=%u recovery_blocks=%u score=%.4f rival=%.4f error=%d ok=%d guarded_rf_us=%" PRId64 " guarded_score=%.4f guarded_rival=%.4f\n",
               hop,target,next_epoch,returned-start,first,witness,guard,next_generation,stale,invalid,recovery_blocks,score,rival,(int)e,ok,guarded_rf,guarded_score,guarded_rival);
        printf("BENCH PHASE i=%u apply=%" PRId64 " drained=%" PRId64 " tuner=%" PRId64 " frontend=%" PRId64 " fifo=%" PRId64 " resume_requested=%" PRId64 " first_observed=%" PRId64 " combined=%d ok=%d\n",
            hop,timing.apply_started_us,timing.transfers_drained_us,timing.tuner_done_us,timing.frontend_done_us,timing.fifo_done_us,timing.resume_requested_us,timing.first_observed_us,timing.combined_bandwidth,timing_ok);
#if CONFIG_ESP_RTL_SDR_P1
        if (p1_diag && (!capture_p1(h) || rtl_p1_stats(h,&p1_last,true)!=ESP_OK)) ok=false;
#endif
        if (!ok) { failures++; break; }
        epoch=next_epoch; generation=next_generation; completed++;
        /* Let the UART transmit without blocking acquisition for extended runs. */
        vTaskDelay(1);
    }
cleanup:
#if CONFIG_ESP_RTL_SDR_P1
    if (!p1_diag && rtl_p1_stats(h,&p1_last,false)==ESP_OK) print_p1();
    esp_rtl_sdr_metrics_t metrics={0};
    if (esp_rtl_sdr_get_metrics(h,&metrics)==ESP_OK)
        printf("BENCH HEALTH last_error=%u slot_starve_blocks=%u ring_overrun_blocks=%u internal_free=%u\n",
            (unsigned)metrics.last_error,(unsigned)metrics.slot_starve_blocks,(unsigned)metrics.ring_overrun_blocks,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
#endif
    e=esp_rtl_sdr_uninstall(h);
    if (e!=ESP_OK) { printf("BENCH ERROR uninstall=%d; reboot required\n",(int)e); failures++; printf("BENCH END completed=%u failures=%u\n",completed,failures); for (;;) vTaskDelay(pdMS_TO_TICKS(1000)); }
done:
    printf("BENCH END completed=%u failures=%u\n",completed,failures);
}

void app_main(void)
{
    char line[160]; size_t used=0; bool overflow=false;
    puts("BENCH READY: RUN rate bytes count freqA freqB hops [toneOffsetA toneOffsetB]; GRACE ms; GUARD us; TRACE ON/OFF");
#if CONFIG_ESP_RTL_SDR_P1
    puts("BENCH P1: EP0 SYNC|PROGRAM; DIAG ON|OFF; PREPARE freqA freqB|OFF; EXECUTE rate bytes count hops; COUNTERS; CLEAR");
#endif
    if (!bench_enable_power()) { puts("BENCH ERROR Tab5 USB power"); return; }
    puts("BENCH VBUS: Tab5 latch or external supply; voltage not measured. One RUN per boot.");
    for (;;) {
        int c=getchar();
        if (c==EOF) { clearerr(stdin); vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (c=='\r' || c=='\n') {
            if (overflow) puts("BENCH ERROR line too long");
            else if (used) {
                line[used]=0;
#if CONFIG_ESP_RTL_SDR_P1
                uint32_t plan_a=0,plan_b=0;
#endif
                unsigned rate,size,count,a,b,hops; int oa=0,ob=0, consumed=0;
                int n=sscanf(line,"RUN %u %u %u %u %u %u %d %d %n",&rate,&size,&count,&a,&b,&hops,&oa,&ob,&consumed);
                if (n==8 && line[consumed]==0) run(rate,size,count,a,b,hops,oa,ob,true);
                else if (sscanf(line,"RUN %u %u %u %u %u %u %n",&rate,&size,&count,&a,&b,&hops,&consumed)==6 && line[consumed]==0)
                    run(rate,size,count,a,b,hops,0,0,false);
#if CONFIG_ESP_RTL_SDR_P1
                else if (!run_started && (!strcmp(line,"EP0 SYNC") || !strcmp(line,"EP0 PROGRAM"))) {
                    p1_engine=!strcmp(line,"EP0 PROGRAM"); if (!p1_engine) p1_prepared=false;
                    printf("BENCH %s\n",line);
                }
                else if (!run_started && (!strcmp(line,"DIAG ON") || !strcmp(line,"DIAG OFF"))) {
                    p1_diag=!strcmp(line,"DIAG ON"); printf("BENCH %s\n",line);
                }
                else if (!run_started && !strcmp(line,"PREPARE OFF")) { p1_prepared=false; puts("BENCH PREPARE OFF"); }
                else if (!run_started && p1_engine && sscanf(line,"PREPARE %u %u %n",&a,&b,&consumed)==2 &&
                    !line[consumed] && esp_rtl_sdr_normalize_frequency(a,&plan_a) && esp_rtl_sdr_normalize_frequency(b,&plan_b) && plan_a!=plan_b) {
                    p1_a=plan_a; p1_b=plan_b; p1_prepared=true; printf("BENCH PREPARE queued %" PRIu32 " %" PRIu32 "\n",p1_a,p1_b);
                }
                else if (p1_prepared && sscanf(line,"EXECUTE %u %u %u %u %n",&rate,&size,&count,&hops,&consumed)==4 && !line[consumed])
                    run(rate,size,count,p1_a,p1_b,hops,0,0,false);
                else if (!strcmp(line,"COUNTERS")) print_p1();
                else if (!strcmp(line,"CLEAR")) { memset(&p1_last,0,sizeof(p1_last)); puts("BENCH saved counters cleared"); }
#endif
                else if (sscanf(line,"GRACE %u %n",&rate,&consumed)==1 && line[consumed]==0 && rate<=800 && !run_started) { grace_ms=rate; printf("BENCH GRACE %u\n",rate); }
                else if (sscanf(line,"GUARD %u %n",&rate,&consumed)==1 && line[consumed]==0 && rate<=1000000 && !run_started) { guard_us=rate; printf("BENCH GUARD %u\n",rate); }
                else if (!strcmp(line,"TRACE ON")) { esp_log_level_set("esp_rtl_sdr",ESP_LOG_DEBUG); puts("BENCH TRACE ON"); }
                else if (!strcmp(line,"TRACE OFF")) { esp_log_level_set("esp_rtl_sdr",ESP_LOG_INFO); puts("BENCH TRACE OFF"); }
                else puts("BENCH ERROR expected RUN, GRACE 0..800, GUARD 0..1000000 before RUN, or TRACE ON/OFF");
            }
            used=0; overflow=false;
        } else if (used+1<sizeof(line) && !overflow) line[used++]=(char)c;
        else overflow=true;
    }
}
