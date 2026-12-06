// Compiled inside the driver to keep the descriptor and lifecycle ownership private.
static void ep0_program_cb(usb_transfer_t *x)
{
    auto *h = static_cast<esp_rtl_sdr_handle *>(x->context);
    if (h->ep0_trace_enabled) h->ep0_cb_entry = esp_timer_get_time();
    h->ctrl_status = x->status == USB_TRANSFER_STATUS_COMPLETED ? ESP_OK : ESP_FAIL;
    h->ctrl_stall = x->status == USB_TRANSFER_STATUS_STALL;
    h->ctrl_data_len = rtl_usb::ctrl_data_bytes(x->actual_num_bytes);
    if (h->ep0_trace_enabled) h->ep0_cb_retire = esp_timer_get_time();
    h->ctrl_inflight.store(false, std::memory_order_release);
}

static esp_err_t ep0_result(rtl_ep0::Result result)
{
    using R = rtl_ep0::Result;
    switch (result) {
    case R::Success: return ESP_OK;
    case R::Timeout: case R::Deadline: return ESP_RTL_SDR_ERR_TIMEOUT;
    case R::Stale: return ESP_RTL_SDR_ERR_NOT_STREAMING;
    case R::Stall: return ESP_FAIL;
    case R::Invalid: return ESP_ERR_INVALID_ARG;
    default: return ESP_RTL_SDR_ERR_USB;
    }
}

// Caller owns ep0_gate. The requesting task keeps ctrl_mutex through the final
// result. This step never sleeps or pumps events and submits at most one URB.
static void ep0_dispatch(esp_rtl_sdr_handle *h)
{
    using namespace rtl_ep0;
    auto &c = h->ep0_cursor;
    auto *x = h->ctrl_xfer;
    const int64_t now = esp_timer_get_time();
    const bool live = h->ep0_device && h->dev == h->ep0_device && h->streaming &&
        !h->device_gone && !h->stop_inflight && !h->destroying &&
        !h->ep_stall_recover && h->control_mailbox.epoch() == h->ep0_epoch;
    auto action = c.next(now, live);
    if (c.pending && !h->ctrl_inflight.load(std::memory_order_acquire)) {
        if (h->ep0_trace_enabled) {
            auto &trace = h->ep0_attempt;
            trace.callback=h->ep0_cb_entry; trace.retire=h->ep0_cb_retire;
            trace.dispatch=now; trace.usb_status=x->status;
            trace.result = action==Action::Finish ? ep0_result(c.result) : h->ctrl_status;
            if (rtl_usb::is_in(trace.type))
                std::memcpy(trace.payload,x->data_buffer+sizeof(usb_setup_packet_t),std::min<size_t>(8,h->ctrl_data_len));
            h->ep0_trace.append(trace);
        }
        c.completed(h->ep0_program,now,h->ctrl_stall ? Completion::Stall :
                    h->ctrl_status==ESP_OK ? Completion::Ok : Completion::Failed,
                    x->data_buffer+sizeof(usb_setup_packet_t),h->ctrl_data_len);
        action=c.next(now,live);
    } else if (action==Action::Finish && c.pending && h->ep0_trace_enabled) {
        h->ep0_attempt.dispatch=now; h->ep0_attempt.result=ep0_result(c.result);
        h->ep0_trace.append(h->ep0_attempt);
    }
    if (action==Action::Wait) return;
    if (action==Action::Submit) {
        const auto &r=h->ep0_program.ops[c.index].record;
        auto *setup=reinterpret_cast<usb_setup_packet_t *>(x->data_buffer);
        setup->bmRequestType=r.request_type; setup->bRequest=0;
        setup->wValue=r.value; setup->wIndex=r.index; setup->wLength=r.length;
        if (!rtl_usb::is_in(r.request_type))
            std::memcpy(x->data_buffer+sizeof(*setup),r.data,r.length);
        x->num_bytes=sizeof(*setup)+r.length;
        x->device_handle=h->ep0_device; x->bEndpointAddress=0;
        x->callback=ep0_program_cb; x->context=h; x->timeout_ms=h->cfg.control_timeout_ms;
        c.submitted(now,(int64_t(h->cfg.control_timeout_ms)+200)*1000);
        auto &trace=h->ep0_attempt;
        if (h->ep0_trace_enabled) {
            trace={}; trace.prepare=now; trace.type=r.request_type;
            trace.value=r.value; trace.index=r.index; trace.length=r.length;
            trace.sequence=h->ep0_sequence; trace.operation=c.index;
            trace.attempt=c.attempt; trace.usb_status=-1;
            if (!rtl_usb::is_in(r.request_type)) std::memcpy(trace.payload,r.data,r.length);
            trace.submit=esp_timer_get_time();
        }
        h->ctrl_inflight.store(true,std::memory_order_release);
        const auto ret=usb_host_transfer_submit_control(h->client,x);
        ++h->ep0_submissions;
        if (h->ep0_trace_enabled) trace.submitted=esp_timer_get_time();
        if (ret==ESP_OK) return;
        h->ctrl_inflight.store(false,std::memory_order_release);
        c.result=Result::Submit;
        if (h->ep0_trace_enabled) { trace.result=ret; h->ep0_trace.append(trace); }
    }
    h->ep0_running=false;
    xSemaphoreGive(h->ctrl_sem);
}

static bool ep0_eligible(esp_rtl_sdr_handle *h)
{
    return h->ep0_engine_enabled && h->retune_busy && h->pause_resubmit &&
           xTaskGetCurrentTaskHandle()!=h->client_task &&
           (h->profile==RtlProfileId::BlogV4L || h->profile==RtlProfileId::BlogV4);
}

static esp_err_t ep0_execute(esp_rtl_sdr_handle *h,const rtl_ep0::Program &p)
{
    if (xSemaphoreTake(h->ctrl_mutex,kQueryLockTicks)!=pdTRUE) return ESP_RTL_SDR_ERR_BUSY;
    if (h->ctrl_inflight || !h->dev || h->device_gone) {
        xSemaphoreGive(h->ctrl_mutex);
        return ESP_RTL_SDR_ERR_USB;
    }
    xSemaphoreTake(h->ep0_gate,portMAX_DELAY);
    // P0 has no end-to-end sequence timeout. Bound this experiment explicitly.
    constexpr uint32_t budget_ms=2000;
    h->ep0_program=p;
    if (!h->ep0_cursor.start(p,esp_timer_get_time()+budget_ms*1000)) {
        xSemaphoreGive(h->ep0_gate); xSemaphoreGive(h->ctrl_mutex);
        return ESP_ERR_INVALID_ARG;
    }
    h->ep0_device=h->dev; h->ep0_epoch=h->control_mailbox.epoch();
    ++h->ep0_sequence; ++h->ep0_programs;
    xSemaphoreTake(h->ctrl_sem,0);
    h->ep0_running=true;
    xSemaphoreGive(h->ep0_gate);
    usb_host_client_unblock(h->client);
    ++h->ep0_waits;
    xSemaphoreTake(h->ctrl_sem,pdMS_TO_TICKS(budget_ms+20));
    xSemaphoreTake(h->ep0_gate,portMAX_DELAY);
    if (h->ep0_running) {
        h->ep0_cursor.result=rtl_ep0::Result::Deadline;
        h->ep0_running=false;
    }
    h->ep0_wait_return=esp_timer_get_time();
    const auto err=ep0_result(h->ep0_cursor.result);
    xSemaphoreGive(h->ep0_gate);
    xSemaphoreGive(h->ctrl_mutex);
    return err;
}
