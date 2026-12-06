// Benchmark-only entry points. Slots are handle-owned; no external pointers survive teardown.
esp_err_t rtl_p1_configure(esp_rtl_sdr_handle_t h,bool engine,bool trace)
{
    if (!handle_ok(h)) return ESP_ERR_INVALID_ARG;
    HandleLock lock(h,kQueryLockTicks);
    if (!lock.ok() || h->state!=ESP_RTL_SDR_STATE_IDLE || h->start_inflight ||
        h->stop_inflight || h->destroying || h->uninstall_active) return ESP_ERR_INVALID_STATE;
    h->ep0_engine_enabled=engine;
    h->ep0_trace_enabled=trace;
    return ESP_OK;
}

esp_err_t rtl_p1_prepare(esp_rtl_sdr_handle_t h,unsigned slot,uint32_t rf_hz)
{
    uint32_t rf=0;
    if (!handle_ok(h) || slot>=2 || !esp_rtl_sdr_normalize_frequency(rf_hz,&rf)) return ESP_ERR_INVALID_ARG;
    HandleLock lock(h,kQueryLockTicks);
    if (!lock.ok() || h->destroying || h->stop_inflight || h->start_inflight || !h->streaming ||
        h->device_gone || h->ep0_sideband_busy.exchange(true)) return ESP_RTL_SDR_ERR_BUSY;
    struct Release { esp_rtl_sdr_handle *h; ~Release(){ h->ep0_sideband_busy=false; } } release{h};
    if (!h->ep0_engine_enabled || (h->profile!=RtlProfileId::BlogV4 && h->profile!=RtlProfileId::BlogV4L) ||
        rate_uses_measured_bandwidth(h->sample_rate_sps)) return ESP_RTL_SDR_ERR_UNSUPPORTED;
    const auto epoch=h->control_mailbox.epoch();
    if (!epoch || h->retune_busy || h->ep_stall_recover || !h->control_configuration_certain ||
        h->control_mailbox.pending() || !rtl_profile_supports_rf_hz(h->profile,rf) ||
        h->hf_direct_min_hz!=h->hf_direct_requested_min_hz.load()) return ESP_ERR_INVALID_STATE;
    esp_rtl_sdr_handle::Prepared p{};
    p.epoch=epoch; p.config_revision=ep0_config_revision(h); p.device=h->dev; p.profile=h->profile;
    p.rf=rf; p.rate=h->sample_rate_sps; p.route=h->hf_direct_min_hz; p.recoveries=h->ep_recoveries;
    p.tuner_hz=apply_freq_correction_hz(rtl_profile_tuner_frequency_hz(p.profile,rf,hf_direct_route(h,rf)),h->freq_correction_ppm);
    p.if_hz=rtl_profile_pll_if_offset_hz(p.profile);
    if (!encode_r820_pll(p.tuner_hz,rtl_profile_pll_xtal_hz(p.profile),p.if_hz,
        p.pll,p.pll+1,p.pll+2,p.pll+3,p.pll+4)) return ESP_RTL_SDR_ERR_BAD_FREQ;
    h->ep0_plans[slot]=p;
    h->ep0_plan_invalid[slot]=false;
    return ep0_plan_current(h,slot) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t rtl_p1_execute(esp_rtl_sdr_handle_t h,unsigned slot)
{
    if (!handle_ok(h) || slot>=2) return ESP_ERR_INVALID_ARG;
    uint64_t epoch;
    bool deferred;
    {
        HandleLock lock(h,kQueryLockTicks);
        if (!lock.ok() || !h->streaming || h->stop_inflight || h->destroying || !ep0_plan_current(h,slot))
            return ESP_ERR_INVALID_STATE;
        epoch=h->ep0_plans[slot].epoch;
        const int64_t request=(int64_t(slot+1)<<32) | h->ep0_plans[slot].rf;
        if (!h->control_mailbox.publish(epoch,rtl_control::Kind::Frequency,request)) return ESP_ERR_INVALID_STATE;
        deferred=check_not_reentrant(h)==ESP_RTL_SDR_ERR_REENTRANT;
    }
    return deferred ? ESP_OK : apply_pending_retune(h,epoch);
}

esp_err_t rtl_p1_stats(esp_rtl_sdr_handle_t h,rtl_p1_stats_t *out,bool clear)
{
    if (!handle_ok(h) || !out) return ESP_ERR_INVALID_ARG;
    HandleLock lock(h,kQueryLockTicks);
    if (!lock.ok() || h->destroying || h->ep0_sideband_busy.exchange(true)) return ESP_RTL_SDR_ERR_BUSY;
    if (xSemaphoreTake(h->ctrl_mutex,0)!=pdTRUE) { h->ep0_sideband_busy=false; return ESP_RTL_SDR_ERR_BUSY; }
    *out={h->ep0_trace.total,static_cast<uint32_t>(h->ep0_trace.size()),h->ep0_programs,h->ep0_submissions,
        h->ep0_waits,h->ep0_plan_hits,sizeof(h->ep0_plans),sizeof(*h),h->ep0_sequence,h->ep0_cursor.index,
        static_cast<uint32_t>(h->ep0_cursor.result),h->ep0_wait_return};
    if (clear) {
        h->ep0_trace.clear(); h->ep0_programs=h->ep0_submissions=h->ep0_waits=h->ep0_plan_hits=0;
        h->ep0_operation=0;
    }
    xSemaphoreGive(h->ctrl_mutex);
    h->ep0_sideband_busy=false;
    return ESP_OK;
}

esp_err_t rtl_p1_trace(esp_rtl_sdr_handle_t h,uint64_t ordinal,rtl_ep0_trace_t *out)
{
    if (!handle_ok(h) || !out) return ESP_ERR_INVALID_ARG;
    HandleLock lock(h,kQueryLockTicks);
    if (!lock.ok() || h->destroying || xSemaphoreTake(h->ctrl_mutex,0)!=pdTRUE) return ESP_RTL_SDR_ERR_BUSY;
    const auto first=h->ep0_trace.total-h->ep0_trace.size();
    const bool kept=ordinal>=first && ordinal<h->ep0_trace.total;
    if (kept) *out=h->ep0_trace.at(ordinal-first);
    xSemaphoreGive(h->ctrl_mutex);
    return kept ? ESP_OK : ESP_ERR_NOT_FOUND;
}
