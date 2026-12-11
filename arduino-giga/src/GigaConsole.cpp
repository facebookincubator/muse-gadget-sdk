/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaConsole.h"
#include "GigaSerialLog.h"
#include <SDRAM.h>
#include "GigaAvatar.h"
#include "GigaDisplay.h"
#include "GigaMemory.h"
#include "GigaStorage.h"
#include "GigaConfig.h"
#include "GigaPairing.h"
#include "GigaNetwork.h"
#include "GigaVersion.h"
#include "GigaTime.h"
#include "GigaCapture.h"
#include "GigaGadget.h"
#include "GigaJack.h"
#include "voice/giga_voice.h"
#include <mbed.h>
#include <Arduino.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#if !CONFIG_GIGA_MIC_JACK
extern "C" {
extern volatile uint32_t g_pdm_start_stage,g_pdm_start_status,g_pdm_start_dma_cr;
extern volatile uint32_t g_pdm_start_dma_ndtr,g_pdm_start_dma_par,g_pdm_start_filter_state;
extern volatile uint32_t g_pdm_start_clock_hz,g_pdm_start_channel_cfg;
}
#endif
#ifndef GIGA_ENABLE_BENCH_CONSOLE
#define GIGA_ENABLE_BENCH_CONSOLE 0
#endif
static char line[512]={};static size_t lineUsed=0;static bool overflow=false;
static uint8_t *incoming=nullptr;static size_t wanted=0,received=0;static int imageW=0,imageH=0;
static uint32_t expectedCRC=0,lastByte=0,lastAck=0;
static uint32_t boundedAge(uint64_t age) {return age>0xffffffffull?0xffffffffu:static_cast<uint32_t>(age);}
static void pdm_start_diagnostics_line() {
#if !CONFIG_GIGA_MIC_JACK
    uint32_t v[11];
    core_util_critical_section_enter();
    v[0]=g_pdm_start_stage;v[1]=g_pdm_start_status;v[2]=g_pdm_start_dma_cr;
    v[3]=g_pdm_start_dma_ndtr;v[4]=g_pdm_start_dma_par;v[5]=g_pdm_start_filter_state;
    v[6]=g_pdm_start_clock_hz;v[7]=g_pdm_start_channel_cfg;
    v[8]=RCC->CR;v[9]=RCC->D2CCIP1R;v[10]=RCC->PLLCFGR;
    core_util_critical_section_exit();
    giga_log().print("MG_GIGA PDMSTART stage=");giga_log().print(v[0]);
    giga_log().print(" result=");giga_log().print(v[1]);
    giga_log().print(" dma_cr=");giga_log().print(v[2]);
    giga_log().print(" dma_ndtr=");giga_log().print(v[3]);
    giga_log().print(" dma_par=");giga_log().print(v[4]);
    giga_log().print(" filter_state=");giga_log().print(v[5]);
    giga_log().print(" clock_hz=");giga_log().print(v[6]);
    giga_log().print(" channel_cfg=");giga_log().print(v[7]);
    giga_log().print(" rcc_cr=");giga_log().print(v[8]);
    giga_log().print(" rcc_d2ccip1r=");giga_log().print(v[9]);
    giga_log().print(" pllcfgr=");giga_log().println(v[10]);
#endif
}
static void voice_diagnostics_line() {
    giga::voice::Diagnostics d;giga_voice_diagnostics(d);
    // A separate bounded line: no PCM, transcript, reply text or remote ids.
    giga_log().print("MG_GIGA VOICE phase=");giga_log().print(giga::voice::PhaseName(d.phase));
    giga_log().print(" view_phase=");giga_log().print(giga::voice::PhaseName(d.view_phase));
    giga_log().print(" press=");giga_log().print(d.press);giga_log().print(" taken=");giga_log().print(d.last_press);
    giga_log().print(" release_seen=");giga_log().print(d.release_seen);giga_log().print(" cancel_seen=");giga_log().print(d.cancel_seen);
    giga_log().print(" released=");giga_log().print(d.released?1:0);giga_log().print(" note_open=");giga_log().print(d.note_open?1:0);
    giga_log().print(" sub_open=");giga_log().print(d.sub_open?1:0);giga_log().print(" pending=");giga_log().print(d.chunk_pending?1:0);
    giga_log().print(" pending_last=");giga_log().print(d.chunk_last?1:0);giga_log().print(" final_sent=");giga_log().print(d.final_sent?1:0);
    giga_log().print(" note_done=");giga_log().print(d.note_done?1:0);giga_log().print(" note_complete=");giga_log().print(d.note_complete?1:0);
    giga_log().print(" sub_done=");giga_log().print(d.sub_done?1:0);giga_log().print(" sub_complete=");giga_log().print(d.sub_complete?1:0);
    giga_log().print(" ack_parsed=");giga_log().print(d.ack_parsed?1:0);giga_log().print(" note_http=");giga_log().print(d.note_http);
    giga_log().print(" sub_http=");giga_log().print(d.sub_http);giga_log().print(" pcm_bytes=");giga_log().print(d.pcm_bytes);
    giga_log().print(" stage_bytes=");giga_log().print(d.stage_len);giga_log().print(" pending_bytes=");giga_log().print(d.chunk_len);
    giga_log().print(" ack_bytes=");giga_log().print(d.ack_len);giga_log().print(" row_bytes=");giga_log().print(d.row_len);
    giga_log().print(" ring_used=");giga_log().print(d.ring_used);
    giga_log().print(" ring_capacity=");giga_log().print(d.ring_capacity);giga_log().print(" ring_peak=");giga_log().print(d.ring_peak);
    giga_log().print(" capture_pcm_bytes=");giga_log().print(d.capture_pcm_bytes);giga_log().print(" accepted_body_bytes=");giga_log().print(d.accepted_body_bytes);
    giga_log().print(" upload_failure=");giga_log().print(giga::voice::UploadFailureName(static_cast<giga::voice::UploadFailure>(d.upload_failure)));
    giga_log().print(" upload_stall_ms=");giga_log().print(boundedAge(d.upload_stall_ms));
    giga_log().print(" turn_ms=");giga_log().print(boundedAge(d.turn_age_ms));
    giga_log().print(" release_ms=");giga_log().print(boundedAge(d.release_age_ms));giga_log().print(" end_ms=");giga_log().print(boundedAge(d.end_age_ms));
    giga_log().print(" progress_ms=");giga_log().print(boundedAge(d.progress_age_ms));
    giga_log().print(" open_busy=");giga_log().print(d.open_busy);giga_log().print(" send_busy=");giga_log().print(d.send_busy);
    giga_log().print(" sub_busy=");giga_log().print(d.sub_busy);giga_log().print(" sends_ok=");giga_log().print(d.sends_ok);
    giga_log().print(" rows=");giga_log().print(d.rows_parsed);giga_log().print(" unrelated_rows=");giga_log().print(d.rows_unrelated);
    giga_log().print(" final_attempts=");giga_log().print(d.final_attempts);
    giga_log().print(" wire_peak=");giga_log().print(d.wire_record_peak);giga_log().print(" wire_dropped=");giga_log().print(d.wire_records_dropped);
    giga_log().print(" wire_over_limit=");giga_log().print(d.wire_records_over_limit);giga_log().print(" other_chat=");giga_log().print(d.rows_other_chat);
    giga_log().print(" foreign_parent=");giga_log().print(d.rows_foreign_parent);giga_log().print(" unbound=");giga_log().print(d.rows_unbound);
    giga_log().print(" self_parent=");giga_log().print(d.rows_self_parent);giga_log().print(" user_boundaries=");giga_log().print(d.other_user_boundaries);
    giga_log().print(" early_overflows=");giga_log().print(d.early_event_overflows);giga_log().print(" bound_replies=");giga_log().print(d.bound_replies);
    giga_log().print(" ack_chat=");giga_log().print(d.ack_session_known?1:0);giga_log().print(" scope_chat=");giga_log().print(d.scope_session_known?1:0);
    giga_log().print(" chat_from_user=");giga_log().print(d.session_from_user?1:0);giga_log().print(" answer_window=");giga_log().println(d.answer_window?1:0);
}
void giga_console_status() {
    (void)giga_log_begin();
    const muse_avatar_image_t *image=muse_avatar_acquire();
    giga_log().print("MG_GIGA STATUS board=arduino-giga-r1 sdk_renderer=");giga_log().print(giga_display_ready()?1:0);
    giga_log().print(" firmware_version=");giga_log().print(giga_firmware_version());
    giga_log().print(" build_sha=");giga_log().print(giga_build_sha());
    giga_log().print(" sdk_pairing=");giga_log().print(giga_pairing_ready()?1:0);
    giga_log().print(" paired=");giga_log().print(!giga_config_unknown() && giga_config_provisioned()?1:0);
    giga_log().print(" config_unknown=");giga_log().print(giga_config_unknown()?1:0);
    giga_log().print(" pair_button_disabled=");giga_log().print(giga_display_pair_disabled()?1:0);
    giga_log().print(" user_fs=");giga_log().print(!strcmp(giga_storage_status(),"User filesystem mounted")?"mounted":"unavailable");
    GigaNetworkStatus net;giga_network_status(net);
    giga_log().print(" sdk_link=");giga_log().print(net.link?1:0);giga_log().print(" registered=");giga_log().print(net.registered?1:0);
    giga_log().print(" net=");giga_log().print(net.phase_name);giga_log().print(" net_reason=");giga_log().print(net.reason);
    giga_log().print(" wifi=");giga_log().print(net.wifi?1:0);giga_log().print(" binding=");giga_log().print(net.binding);
    giga_log().print(" wifi_attempts=");giga_log().print(net.wifi_join_attempts);giga_log().print(" wifi_join_ms=");giga_log().print(net.wifi_join_ms);
    giga_log().print(" wifi_join_result=");giga_log().print(net.wifi_join_result);giga_log().print(" wifi_scans=");giga_log().print(net.wifi_scan_completions);
    giga_log().print(" wifi_scan_pending=");giga_log().print(net.wifi_scan_pending?1:0);
    GigaClockStatus clock;giga_clock_status(clock);
    giga_log().print(" clock_valid=");giga_log().print(clock.valid?1:0);giga_log().print(" clock_source=");giga_log().print(clock.source);
    giga_log().print(" clock_error=");giga_log().print(clock.error);giga_log().print(" ntp_attempts=");giga_log().print(clock.attempts);
    giga_log().print(" ntp_failures=");giga_log().print(clock.failures);
    giga_log().print(" last_close=");giga_log().print(net.last_close);
    giga_log().print(" uptime_ms=");giga_log().print(millis());
    giga_log().print(" sessions=");giga_log().print(net.sessions);giga_log().print(" reconnects=");giga_log().print(net.reconnects);
    giga_log().print(" heartbeats=");giga_log().print(net.heartbeats);
    giga_log().print(" console_dropped=");giga_log().print(giga_log_dropped());giga_log().print(" console_stalls=");giga_log().print(giga_log_stalls());
    giga_log().print(" console_stack_size=2048 console_stack_peak=");giga_log().print(giga_log_stack_peak());
    giga_log().print(" heap_free=");giga_log().print(net.heap_free);giga_log().print(" heap_used=");giga_log().print(net.heap_used);
    giga_log().print(" heap_peak=");giga_log().print(net.heap_peak);giga_log().print(" heap_fail=");giga_log().print(net.heap_alloc_failures);
    giga_log().print(" ca_ready=");giga_log().print(net.ca_ready?1:0);giga_log().print(" ca_roots=");giga_log().print(net.ca_parsed);
    giga_log().print(" ca_failed=");giga_log().print(net.ca_failed);giga_log().print(" ca_rc=");giga_log().print(net.ca_parse_rc);
    giga_log().print(" ca_heap=");giga_log().print(net.ca_heap_bytes);giga_log().print(" ca_der_bytes=");giga_log().print(net.ca_der_bytes);
    giga_log().print(" ca_free_after=");giga_log().print(net.heap_free_after_ca);
    giga_log().print(" tls_free_min=");giga_log().print(net.heap_free_tls_min);giga_log().print(" tls_refused=");giga_log().print(net.tls_budget_refusals);
    giga_log().print(" tls_error=");giga_log().print(net.tls_last_error);giga_log().print(" worker_stack=");giga_log().print(net.worker_stack_size);
    giga_log().print(" worker_stack_peak=");giga_log().print(net.worker_stack_max);
    giga_log().print(" control_busy=");giga_log().print(net.control_busy_replies);giga_log().print(" control_closed=");giga_log().print(net.control_overflow_closes);
    giga_log().print(" sdram_arena=");giga_log().print(net.sdram_arena);
    giga_log().print(" link_ws_rx_cap=");giga_log().print(net.link_ws_rx_cap);giga_log().print(" link_reassembly_cap=");giga_log().print(net.link_reassembly_cap);
    giga_log().print(" link_max_ws_rx=");giga_log().print(net.link_max_ws_rx);giga_log().print(" link_max_service_rx=");giga_log().print(net.link_max_service_rx);
    giga_log().print(" link_tx_bytes=");giga_log().print(net.link_tx_bytes);giga_log().print(" link_tx_busy=");giga_log().print(net.link_tx_would_block);
    giga_log().print(" link_tx_errors=");giga_log().print(net.link_tx_errors);giga_log().print(" link_tx_pending=");giga_log().print(net.link_tx_pending);
    giga_log().print(" link_tx_stall_ms=");giga_log().print(net.link_tx_stall_ms);
    giga_log().print(" frame_too_large=");giga_log().print(net.frame_too_large);giga_log().print(" frame_too_large_streak=");giga_log().print(net.frame_too_large_streak);
    giga_log().print(" too_large_where=");giga_log().print(net.too_large_where);giga_log().print(" too_large_bytes=");giga_log().print(net.too_large_bytes);
    giga_log().print(" avatar_sync=");giga_log().print(net.avatar_result);giga_log().print(" avatar_phase=");giga_log().print(net.avatar_phase);
    giga_log().print(" avatar_ok=");giga_log().print(net.avatar_completions);giga_log().print(" avatar_fail=");giga_log().print(net.avatar_failures);
    giga_log().print(" avatar_http=");giga_log().print(net.avatar_http);giga_log().print(" avatar_bytes=");giga_log().print((unsigned long)net.avatar_bytes);
    giga_log().print(" avatar_identity_bytes=");giga_log().print((unsigned long)net.avatar_identity_bytes);
    giga_log().print(" avatar_file_bytes=");giga_log().print((unsigned long)net.avatar_file_bytes);
    giga_log().print(" avatar_encoded_bytes=");giga_log().print((unsigned long)net.avatar_encoded_bytes);
    giga_log().print(" avatar_reported_total=");giga_log().print((unsigned long)net.avatar_reported_total);
    giga_log().print(" avatar_failed_phase=");giga_log().print(net.avatar_failed_phase);
    giga_log().print(" avatar_failed_offset=");giga_log().print((unsigned long)net.avatar_failed_offset);
    giga_log().print(" avatar_failed_length=");giga_log().print((unsigned long)net.avatar_failed_length);
    giga_log().print(" avatar_whole_fallbacks=");giga_log().print(net.avatar_whole_fallbacks);
    giga_log().print(" avatar_accept_ranges=");giga_log().print(net.avatar_accept_ranges);
    giga_log().print(" avatar_error_code=");giga_log().print(net.avatar_http_error_code[0]?net.avatar_http_error_code:"none");
    giga_log().print(" avatar_published=");giga_log().print(net.avatar_published?1:0);giga_log().print(" avatar_decode=");giga_log().print(net.avatar_decode_error);
    giga_log().print(" origin=");giga_log().print(giga_avatar_origin());
    giga_log().print(" width=");giga_log().print(image?image->data.width:0);giga_log().print(" height=");giga_log().print(image?image->data.height:0);
    giga_log().print(" frames=");giga_log().print(giga_display_frames());giga_log().print(" fps=");giga_log().print(giga_display_fps(),2);
    GigaCaptionStatus caption;giga_display_caption_status(caption);
    giga_log().print(" caption_lines=");giga_log().print(caption.lines);giga_log().print(" caption_first=");giga_log().print(caption.first_line);
    giga_log().print(" caption_visible=");giga_log().print(caption.visible?1:0);giga_log().print(" caption_scrollable=");giga_log().print(caption.scrollable?1:0);
    giga_log().print(" caption_follow=");giga_log().print(caption.follow_tail?1:0);giga_log().print(" caption_dragging=");giga_log().print(caption.dragging?1:0);
    giga_log().print(" caption_gestures=");giga_log().print(caption.gestures);giga_log().print(" caption_changes=");giga_log().print(caption.changes);
    giga_log().print(" render_us=");giga_log().print(giga_display_last_us());
    GigaCaptureStatus mic;giga_capture_status(mic);
    giga_log().print(" mic_ready=");giga_log().print(mic.ready?1:0);giga_log().print(" mic_held=");giga_log().print(mic.held?1:0);
    giga_log().print(" mic_capture=");giga_log().print(mic.capturing?1:0);giga_log().print(" mic_stream=");giga_log().print(mic.streaming?1:0);
    giga_log().print(" mic_rate=");giga_log().print(mic.rate);giga_log().print(" mic_frames=");giga_log().print(mic.frames);
    giga_log().print(" mic_source=");giga_log().print(mic.source);
    giga_log().print(" mic_callbacks=");giga_log().print(mic.callback_blocks);giga_log().print(" mic_measured_rate=");giga_log().print(mic.measured_rate);
    giga_log().print(" pdm_aclk_hz=");giga_log().print(mic.pdm_aclk_hz);giga_log().print(" pdm_clock_hz=");giga_log().print(mic.pdm_clock_hz);
    giga_log().print(" mic_level=");giga_log().print(mic.level,3);giga_log().print(" mic_peak=");giga_log().print(mic.peak,3);
    giga_log().print(" mic_ms=");giga_log().print(mic.elapsed_ms);giga_log().print(" mic_bias_ok=");giga_log().print(mic.bias_ok?1:0);
    giga_log().print(" mic_signal_ok=");giga_log().print(mic.signal_ok?1:0);giga_log().print(" mic_error=");giga_log().print(mic.error);
    giga_log().print(" mic_captures=");giga_log().print(mic.captures);giga_log().print(" mic_sent=");giga_log().print(mic.submitted);
    giga_log().print(" mic_discarded=");giga_log().print(mic.discarded);giga_log().print(" mic_overruns=");giga_log().print(mic.overruns);
    giga_log().print(" mic_fifo_overruns=");giga_log().print(mic.fifo_overruns);giga_log().print(" mic_driver_overruns=");giga_log().print(mic.driver_overruns);
    giga_log().print(" mic_hal_errors=");giga_log().print(mic.hal_errors);giga_log().print(" mic_hal_code=");giga_log().print(mic.hal_error_code);
    giga_log().print(" mic_dma_code=");giga_log().print(mic.dma_error_code);giga_log().print(" mic_dma_remaining=");giga_log().print(mic.dma_remaining);
    giga_log().print(" mic_filter_status=");giga_log().print(mic.filter_status);
    giga_log().print(" mic_irq_callbacks=");giga_log().print(mic.irq_callbacks);giga_log().print(" mic_irq_accepted=");giga_log().print(mic.irq_accepted);
    giga_log().print(" mic_fifo_full=");giga_log().print(mic.fifo_full);giga_log().print(" mic_bad_buffer=");giga_log().print(mic.bad_buffer);
    giga_log().print(" mic_available_bytes=");giga_log().print(mic.last_available);giga_log().print(" mic_read_bytes=");giga_log().print(mic.last_read);
    giga_log().print(" mic_buffer_bytes=");giga_log().print(mic.buffer_bytes);
    giga_log().print(" mic_irq_first_us=");giga_log().print(mic.irq_first_us);giga_log().print(" mic_irq_last_us=");giga_log().print(mic.irq_last_us);
    giga_log().print(" mic_dcache=");giga_log().print(mic.dcache_enabled?1:0);
    giga_log().print(" mic_stack_size=4096 mic_stack_peak=");giga_log().print(mic.stack_peak);
    giga::voice::View voice;(void)giga_voice_view(voice);
    giga_log().print(" voice_phase=");giga_log().print(giga::voice::PhaseName(voice.phase));
    giga_log().print(" voice_turns=");giga_log().print(voice.turns);giga_log().print(" voice_failures=");giga_log().print(voice.failures);
    giga_log().print(" voice_done=");giga_log().print(voice.completed);giga_log().print(" voice_dropped_bytes=");giga_log().print(voice.dropped_audio_bytes);
    giga_log().print(" voice_heard_chars=");giga_log().print(strlen(voice.heard));giga_log().print(" voice_reply_chars=");giga_log().print(strlen(voice.reply));
    giga_log().print(" display_mode=");giga_log().print(giga_display_mode_name());
    giga_log().print(" sdram_free=");giga_log().print(giga_memory_free());giga_log().print(" sdram_largest=");giga_log().print(giga_memory_largest());
    giga_log().print(" sdram_peak=");giga_log().print(giga_memory_peak());
    giga_log().print(" bootloader_crc=");giga_log().print(giga_bootloader_crc());
    giga_log().print(" wifi_partition_crc=");giga_log().print(giga_wifi_partition_crc());
    giga_log().print(" user_partition_bytes=");giga_log().print(giga_user_partition_bytes());
    giga_log().print(" content_epoch=");giga_log().println(muse_avatar_content_epoch());
    muse_avatar_release(image);
    pdm_start_diagnostics_line();
    voice_diagnostics_line();
    giga_pairing_print_diagnostics();
    giga_gadget_print_diagnostics();
}
#if GIGA_ENABLE_BENCH_CONSOLE
static int hexDigit(char c) {
    if(c>='0' && c<='9')return c-'0';
    if(c>='a' && c<='f')return c-'a'+10;
    if(c>='A' && c<='F')return c-'A'+10;
    return -1;
}
static bool decodeHex(const char *text,char *out,size_t cap) {
    if(!strcmp(text,"-")) {out[0]=0;return true;}
    size_t n=strlen(text);if((n&1) || n/2>=cap)return false;
    for(size_t i=0;i<n;i+=2) {int a=hexDigit(text[i]),b=hexDigit(text[i+1]);if(a<0 || b<0 || (a*16+b)==0)return false;out[i/2]=a*16+b;}
    out[n/2]=0;return true;
}
static void configure() {
    unsigned security=0,epoch=0;char ssidHex[65]={},passwordHex[127]={},sdkHex[193]={},extra=0;
    char ssid[33]={},password[64]={},sdk[97]={};
    bool ok=sscanf(line,"config %u %u %64s %126s %192s %c",&security,&epoch,ssidHex,passwordHex,sdkHex,&extra)==5 &&
        (security==0 || security==2) && epoch>=1700000000u && epoch<=2145916800u &&
        decodeHex(ssidHex,ssid,sizeof(ssid)) && decodeHex(passwordHex,password,sizeof(password)) && decodeHex(sdkHex,sdk,sizeof(sdk));
    if(ok) {set_time(epoch);ok=giga_config_connectivity(ssid,password,sdk,security);}
    memset(ssidHex,0,sizeof(ssidHex));memset(passwordHex,0,sizeof(passwordHex));memset(sdkHex,0,sizeof(sdkHex));
    memset(ssid,0,sizeof(ssid));memset(password,0,sizeof(password));memset(sdk,0,sizeof(sdk));
    giga_log().println(ok?"MG_GIGA CONFIG committed=1 secrets_logged=0":"MG_GIGA ERROR config_or_storage");
}
#endif
static void command() {
    if(overflow)giga_log().println("MG_GIGA ERROR header_too_long");
    else if(!strncmp(line,"config ",7)) {
#if GIGA_ENABLE_BENCH_CONSOLE
        configure();
#else
        giga_log().println("MG_GIGA ERROR bench_only");
#endif
    }
    else if(!strcmp(line,"status"))giga_console_status();
    else if(!strncmp(line,"clock.set ",10)) {
        char *end=nullptr;
        unsigned long long epoch=strtoull(line+10,&end,10);
        bool ok=end && *end==0 && end!=line+10 && giga_clock_seed(static_cast<uint64_t>(epoch));
        if(ok)giga_network_kick();
        giga_log().print("MG_GIGA CLOCK accepted=");giga_log().println(ok?1:0);
    }
    else if(!strcmp(line,"memory.spare")) {
        // The SDK arena and all three framebuffers are already reserved.
        // Probe external headroom, free it immediately, and never inspect it.
        constexpr size_t bytes=256u*1024u;
        giga_log().println("MG_GIGA MEMORY_SPARE phase=allocating");
        void *probe=SDRAM.malloc(bytes);
        bool ok=probe!=nullptr;
        giga_log().print("MG_GIGA MEMORY_SPARE phase=freeing allocated=");giga_log().println(ok?1:0);
        if(probe)SDRAM.free(probe);
        giga_log().print("MG_GIGA MEMORY_SPARE bytes=");giga_log().print((unsigned long)bytes);
        giga_log().print(" allocated=");giga_log().print(ok?1:0);giga_log().println(" freed=1");
    }
    else if(!strcmp(line,"avatar.refresh")) {
        GigaNetworkStatus net;giga_network_status(net);
        bool ok=net.registered && net.avatar_ready;
        if(ok)muse_avatar_refresh();
        giga_log().print("MG_GIGA REFRESH queued=");giga_log().println(ok?1:0);
    }
    else if(!strcmp(line,"link.reconnect")) {
        bool queued=giga_network_request_reconnect();
        giga_log().print("MG_GIGA RECONNECT queued=");giga_log().println(queued?1:0);
    }
    else if(!strcmp(line,"tls.trust")) {
        // Parses the public root bundle in RAM on the network worker (heap
        // gated); no connection is made. Numbers only.
        GigaNetworkStatus net;
        bool ready=giga_network_trust_check(15000,&net);
        giga_log().print("MG_GIGA TLS_TRUST ready=");giga_log().print(ready?1:0);
        giga_log().print(" roots=");giga_log().print(net.ca_parsed);giga_log().print(" failed=");giga_log().print(net.ca_failed);
        giga_log().print(" rc=");giga_log().print(net.ca_parse_rc);giga_log().print(" ca_heap=");giga_log().print(net.ca_heap_bytes);
        giga_log().print(" free_before=");giga_log().print(net.heap_free_before_ca);giga_log().print(" free_after=");giga_log().print(net.heap_free_after_ca);
        giga_log().print(" heap_free=");giga_log().print(net.heap_free);giga_log().print(" heap_reserved=");giga_log().print(net.heap_reserved);
        giga_log().print(" heap_peak=");giga_log().print(net.heap_peak);giga_log().print(" refused=");giga_log().print(net.tls_budget_refusals);
        giga_log().print(" worker_stack_peak=");giga_log().println(net.worker_stack_max);
    }
    else if(!strcmp(line,"call") || !strcmp(line,"call=0")) {
        // The CALL button's own request (a USB console needs the board in hand).
        bool end=line[4]=='=';
        bool active=giga_gadget_call().active();
        if(end==active)giga_gadget_call_tap(millis());
        giga_log().print("MG_GIGA CALL requested=");giga_log().print(end?"end":"start");
        giga_log().print(" phase=");giga_log().println(static_cast<int>(giga_gadget_call().phase()));
    }
    else if(!strcmp(line,"call?")) {
        const mg_giga::CallModel &c=giga_gadget_call();
        giga_log().print("MG_GIGA CALL phase=");giga_log().print(static_cast<int>(c.phase()));
        giga_log().print(" live_s=");giga_log().print(c.live_ms(millis())/1000u);
        giga_log().print(" picture=");giga_log().print(c.has_picture()?1:0);
        giga_log().print(" client_ready=");giga_log().println(giga_gadget_client_ready()?1:0);
    }
    else if(!strcmp(line,"jack.line=1") || !strcmp(line,"jack.line=0")) {
        // Line mode: the DAC's output buffer, for amplified speakers or a
        // line input only (GigaJack.h). RAM only: every boot starts safe.
        giga_jack_set_line(line[10]=='1');
        giga_log().print("MG_GIGA JACK_LINE on=");giga_log().println(giga_jack_line()?1:0);
    }
    else if(!strncmp(line,"volume=",7) && line[7]>='0' && line[7]<='9') {
        int v=atoi(line+7);
        giga_gadget_set_volume(static_cast<uint8_t>(v<0?0:v>100?100:v));
        giga_log().print("MG_GIGA VOLUME ");giga_log().println(giga_gadget_volume());
    }
    else if(!strcmp(line,"jack.tone")) {
        bool ok=giga_gadget_jack_tone();
        giga_log().print("MG_GIGA JACK_TONE queued=");giga_log().println(ok?1:0);
    }
    else if(!strcmp(line,"bench.out=1") || !strcmp(line,"bench.out=0")) {
        bool ok=giga_gadget_set_bench(line[10]=='1');
        giga_log().println(ok?"MG_GIGA BENCH_OUT ok=1":"MG_GIGA ERROR bench_only");
    }
    else if(!strcmp(line,"frame.golden")) {
        giga_display_validation_frame();giga_log().print("MG_GIGA GOLDEN native_crc=");giga_log().println(giga_display_avatar_crc());
    } else if(!strcmp(line,"face=idle"))giga_display_mode(MUSE_MODE_IDLE);
    else if(!strcmp(line,"face=thinking"))giga_display_mode(MUSE_MODE_THINKING);
    else if(!strcmp(line,"face=happy"))giga_display_happy();
    else if(!strcmp(line,"face=listening"))giga_display_mode(MUSE_MODE_LISTENING);
    else if(!strcmp(line,"face=speaking"))giga_display_mode(MUSE_MODE_SPEAKING,0.5f);
    else if(!strncmp(line,"asset ",6)) {
        unsigned w=0,h=0,n=0,crc=0;char tail=0;
        if(!GIGA_ENABLE_BENCH_CONSOLE)giga_log().println("MG_GIGA ERROR bench_only");
        else if(sscanf(line,"asset %u %u %u %u %c",&w,&h,&n,&crc,&tail)!=4 || !w || !h || w>466 || h>466 ||
           n!=(size_t)w*h*3u || !giga_memory_admit(n))giga_log().println("MG_GIGA ERROR asset_bounds_or_memory");
        else {
            incoming=static_cast<uint8_t *>(giga_alloc(n));
            if(!incoming)giga_log().println("MG_GIGA ERROR allocation");
            else {imageW=w;imageH=h;wanted=n;received=0;expectedCRC=crc;lastByte=millis();lastAck=0;giga_log().println("MG_GIGA ASSET READY chunk=1024");}
        }
    } else giga_log().println("MG_GIGA ERROR unsupported");
    memset(line,0,sizeof(line));lineUsed=0;overflow=false;
}
bool giga_console_poll() {
    if(incoming && (uint32_t)(millis()-lastByte)>10000) {
        giga_free(incoming);incoming=nullptr;giga_log().println("MG_GIGA ERROR asset_timeout");
    }
    while(Serial.available()) {
        int value=Serial.read();if(value<0)break;
        if(incoming) {
            incoming[received++]=value;lastByte=millis();
            if(received==wanted) {
                bool ok=giga_avatar_publish(incoming,wanted,imageW,imageH,true,expectedCRC,GigaAvatarOrigin::DevelopmentStill);
                if(!ok)giga_free(incoming);
                incoming=nullptr;
                giga_log().println(ok?"MG_GIGA ASSET COMMITTED development_sideload=1 sdk_synced=0":"MG_GIGA ERROR asset_crc_or_publish");
                giga_console_status();
            } else if(received-lastAck>=1024) {lastAck=received;giga_log().print("MG_GIGA ASSET ACK ");giga_log().println(received);}
        } else if(value=='\r')continue;
        else if(value=='\n') {line[lineUsed]=0;command();}
        else if(lineUsed+1<sizeof(line))line[lineUsed++]=value;
        else overflow=true;
    }
    return incoming!=nullptr;
}
