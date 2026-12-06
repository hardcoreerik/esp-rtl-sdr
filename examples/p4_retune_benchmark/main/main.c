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
    for (unsigned hop=0;hop<hops;hop++) {
        const uint32_t target=hop%2?a:b;
        const int expected=hop%2?oa:ob, other=hop%2?ob:oa;
        const int64_t start=esp_timer_get_time();
        e=esp_rtl_sdr_retune_hz(h,target);
        const int64_t returned=esp_timer_get_time();
        int64_t first=-1, witness=-1, guard=-1;
        esp_rtl_sdr_retune_timing_t timing={0};
        unsigned stale=0, invalid=0, recovery_blocks=0;
        double score=0, rival=0;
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
            if (score>=0.6 && score>=4*rival && witness<0) witness=esp_timer_get_time()-start;
            if (witness>=0 && (!guard_us || guard>=0)) break;
        }
        bool timing_ok=timing.apply_started_us>=start && timing.transfers_drained_us>=timing.apply_started_us &&
            timing.tuner_done_us>=timing.transfers_drained_us && timing.frontend_done_us>=timing.tuner_done_us &&
            timing.fifo_done_us>=timing.frontend_done_us && timing.resume_requested_us>=timing.fifo_done_us &&
            timing.first_observed_us>=timing.resume_requested_us;
        bool ok=e==ESP_OK && first>=0 && invalid==0 && timing_ok && (!guard_us || guard>=0) && (!rf || witness>=0);
        printf("BENCH HOP i=%u target=%" PRIu32 " epoch=%" PRIu64 " control_us=%" PRId64 " metadata_us=%" PRId64 " rf_us=%" PRId64 " guard_passed_us=%" PRId64 " generation=%" PRIu64 " stale=%u invalid=%u recovery_blocks=%u score=%.4f rival=%.4f error=%d ok=%d\n",
               hop,target,next_epoch,returned-start,first,witness,guard,next_generation,stale,invalid,recovery_blocks,score,rival,(int)e,ok);
        printf("BENCH PHASE i=%u apply=%" PRId64 " drained=%" PRId64 " tuner=%" PRId64 " frontend=%" PRId64 " fifo=%" PRId64 " resume_requested=%" PRId64 " first_observed=%" PRId64 " combined=%d ok=%d\n",
            hop,timing.apply_started_us,timing.transfers_drained_us,timing.tuner_done_us,timing.frontend_done_us,timing.fifo_done_us,timing.resume_requested_us,timing.first_observed_us,timing.combined_bandwidth,timing_ok);
        if (!ok) { failures++; break; }
        epoch=next_epoch; generation=next_generation; completed++;
        /* Let the UART transmit without blocking acquisition for extended runs. */
        vTaskDelay(1);
    }
cleanup:
    e=esp_rtl_sdr_uninstall(h);
    if (e!=ESP_OK) { printf("BENCH ERROR uninstall=%d; reboot required\n",(int)e); failures++; printf("BENCH END completed=%u failures=%u\n",completed,failures); for (;;) vTaskDelay(pdMS_TO_TICKS(1000)); }
done:
    printf("BENCH END completed=%u failures=%u\n",completed,failures);
}

void app_main(void)
{
    char line[160]; size_t used=0; bool overflow=false;
    puts("BENCH READY: RUN rate bytes count freqA freqB hops [toneOffsetA toneOffsetB]; GRACE ms; GUARD us; TRACE ON/OFF");
    if (!bench_enable_power()) { puts("BENCH ERROR Tab5 USB power"); return; }
    puts("BENCH VBUS: Tab5 latch or external supply; voltage not measured. One RUN per boot.");
    for (;;) {
        int c=getchar();
        if (c==EOF) { clearerr(stdin); vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (c=='\r' || c=='\n') {
            if (overflow) puts("BENCH ERROR line too long");
            else if (used) {
                line[used]=0;
                unsigned rate,size,count,a,b,hops; int oa=0,ob=0, consumed=0;
                int n=sscanf(line,"RUN %u %u %u %u %u %u %d %d %n",&rate,&size,&count,&a,&b,&hops,&oa,&ob,&consumed);
                if (n==8 && line[consumed]==0) run(rate,size,count,a,b,hops,oa,ob,true);
                else if (sscanf(line,"RUN %u %u %u %u %u %u %n",&rate,&size,&count,&a,&b,&hops,&consumed)==6 && line[consumed]==0)
                    run(rate,size,count,a,b,hops,0,0,false);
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
