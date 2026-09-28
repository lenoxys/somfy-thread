// SPDX-License-Identifier: Unlicense
// Somfy RTS -> Matter-over-Thread bridge for ESP32-C6 + CC1101.
// Exposes one lift-only WindowCovering endpoint per shade, created on demand as
// shades are added (up to BLIND_MAX_COUNT). Each shade owns a persisted Matter
// endpoint id resumed on every boot, so its identity is stable across reboots
// and across removal of other shades. The node is a minimal Matter bridge: an
// Aggregator sits on endpoint 1 and each cover carries the Bridged Node device
// type plus a Bridged Device Basic Information NodeLabel, so a controller shows
// each shade's own name instead of the shared product name. Config/backup is
// done over the USB serial console (the contract driven by the WebSerial page).
// No on-device web server.
#include <string.h>
#include <stdlib.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "driver/usb_serial_jtag.h"
#include "nvs_flash.h"
#include "esp_console.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "led_strip.h"

#include <esp_matter.h>
#include <esp_matter_console.h>
#include <app/clusters/window-covering-server/window-covering-server.h>
#include <app-common/zap-generated/cluster-objects.h>
#include <app-common/zap-generated/attributes/Accessors.h>
#include <setup_payload/OnboardingCodesUtil.h>
#include <setup_payload/SetupPayload.h>
#include <setup_payload/QRCodeSetupPayloadGenerator.h>
#include <app/server/Server.h>
#include <app/server/CommissioningWindowManager.h>
#include <credentials/FabricTable.h>
#include <platform/PlatformManager.h>
#include <lib/support/Span.h>
#include <system/SystemClock.h>
#include <esp_openthread.h>
#include <esp_openthread_types.h>
#include <esp_openthread_lock.h>
#include <openthread/logging.h>
#include <openthread/thread.h>
#include <platform/ESP32/OpenthreadLauncher.h>
#include <lib/support/logging/CHIPLogging.h>
#include <lib/support/CodeUtils.h>

extern "C" {
#include "board.h"
#include "cc1101.h"
#include "somfy_rts.h"
#include "somfy_rx.h"
#include "somfy_frame.h"
#include "blind_store.h"
#include "wc_motion.h"
#include "json_escape.h"
}

static const char *TAG = "somfy_thread";

using namespace esp_matter;
using namespace esp_matter::endpoint;
namespace WC = chip::app::Clusters::WindowCovering;
namespace BDBI = chip::app::Clusters::BridgedDeviceBasicInformation;

static cc1101_t   s_cc;
static somfy_rts_t s_rts;
static bool       s_rf_ok = false;

typedef struct { int idx; uint8_t cmd; } rf_job_t;
static QueueHandle_t s_rf_q;
static node_t     *s_node;
static uint16_t    s_wc_ep_ids[BLIND_MAX_COUNT];
static endpoint_t *s_wc_eps[BLIND_MAX_COUNT];
static volatile int64_t s_last_tx_us = 0;

/**
 * Worker that drains the RF queue and transmits. A send is several frames over
 * roughly a second, so it runs here off the Matter/CHIP thread. PROG pairing
 * repeats the frame long enough to emulate a held button; normal commands are a
 * short press. The rolling code is advanced and persisted per send.
 */
static void rf_task(void *arg)
{
    rf_job_t job;
    while (xQueueReceive(s_rf_q, &job, portMAX_DELAY)) {
        shade_t *s = blind_store_get(job.idx);
        if (!s || !s_rf_ok) continue;
        int repeats = (job.cmd == SOMFY_PROG) ? 12 : 3;
        uint16_t rolling = blind_store_next_rolling(job.idx);
        s_last_tx_us = esp_timer_get_time();
        somfy_rts_send(&s_rts, s->addr, rolling, blind_store_freq(), job.cmd, repeats);
        somfy_rx_resume();
    }
}

/**
 * Enqueue an RF command for shade `idx`. Non-blocking; drops if the queue is
 * full or not yet created.
 */
static void app_rf_submit(int idx, uint8_t cmd)
{
    if (!s_rf_q) return;
    rf_job_t job = { idx, cmd };
    xQueueSend(s_rf_q, &job, 0);
}

/**
 * Delegate for a lift-only WindowCovering. Somfy RTS has no position feedback,
 * so movement is driven by direction inferred from target vs current position and
 * the reported position is estimated from travel time (see the timed motion model
 * above). CHIP emits HandleStopMotion immediately after a movement; WC_STOP_GUARD_US
 * distinguishes that auto-call from a genuine user stop.
 */
#define WC_STOP_GUARD_US (500 * 1000)
static int64_t  s_last_move_us = 0;
static uint16_t s_last_move_ep = 0xFFFF;

/**
 * Map a Matter endpoint id back to its shade index.
 * @return The index, or -1 if the endpoint is not a shade.
 */
static int ep_to_idx(uint16_t ep)
{
    for (int i = 0; i < BLIND_MAX_COUNT; i++)
        if (s_wc_ep_ids[i] == ep) return i;
    return -1;
}

/**
 * Timed position estimate. Somfy RTS gives no feedback, so once a shade starts
 * moving we ramp its reported CurrentPositionLiftPercent100ths linearly toward
 * the target over the configured travel time, reporting intermediate values so
 * controllers show motion. All motion state and every attribute write is funnelled
 * onto the Matter/CHIP thread (the delegate runs there; the RX task and the
 * periodic timer hop over via ScheduleWork), so no locking is needed here.
 */
typedef struct {
    bool     active;
    uint16_t from;
    uint16_t target;
    int64_t  start_us;
    int64_t  dur_us;
    int64_t  lag_us;
    bool     send_stop;
} motion_t;
static motion_t          s_motion[BLIND_MAX_COUNT];
static esp_timer_handle_t s_motion_timer;
static bool               s_motion_timer_on;

/**
 * Write a shade's CurrentPositionLiftPercent100ths. Setting the attribute directly
 * (not through the delegate) does not re-trigger HandleMovement, so there is no
 * feedback loop. No-op if the shade has no live endpoint.
 */
static void wc_set_current(int idx, uint16_t pos)
{
    if (!s_wc_ep_ids[idx]) return;
    chip::app::DataModel::Nullable<chip::Percent100ths> p(pos);
    WC::Attributes::CurrentPositionLiftPercent100ths::Set(s_wc_ep_ids[idx], p);
}

#define WC_OP_STOPPED 0
#define WC_OP_OPENING 1
#define WC_OP_CLOSING 2

/**
 * Report a shade's WindowCovering OperationalStatus so a controller shows the
 * cover as moving (and, for a controller-initiated move, tracks the ramping
 * position rather than jumping to target only when the move ends). `state` is
 * the 2-bit operational code (0 stopped, 1 opening, 2 closing) replicated into
 * the global and lift fields. No-op without a live endpoint.
 */
static void wc_set_opstatus(int idx, uint8_t state)
{
    if (!s_wc_ep_ids[idx]) return;
    esp_matter_attr_val_t v = esp_matter_bitmap8(state | (state << 2));
    attribute::update(s_wc_ep_ids[idx], WC::Id, WC::Attributes::OperationalStatus::Id, &v);
}

/**
 * Persist a shade's settled position so it survives a reboot. Called only when a
 * move settles (completes, freezes, or snaps), never mid-ramp, keeping NVS writes
 * to roughly one per move. A blocking flash write on the Matter thread, but rare.
 */
static void motion_persist(int idx, uint16_t pos)
{
    shade_t *s = blind_store_get(idx);
    if (!s || s->pos == pos) return;
    s->pos = pos;
    blind_store_save();
}

/**
 * @return The shade's last reported position, or 0 (fully open) if unknown. The
 *         persisted estimate is restored on boot; a full open/close re-zeros it.
 */
static uint16_t wc_get_current(int idx)
{
    chip::app::DataModel::Nullable<chip::Percent100ths> cur;
    if (s_wc_ep_ids[idx]
            && WC::Attributes::CurrentPositionLiftPercent100ths::Get(s_wc_ep_ids[idx], cur)
                   == chip::Protocols::InteractionModel::Status::Success && !cur.IsNull())
        return cur.Value();
    return 0;
}

/**
 * @return The mid-ramp interpolated position of an active move right now.
 */
static uint16_t motion_now(const motion_t *m)
{
    return wc_motion_lerp(m->from, m->target, esp_timer_get_time() - m->start_us, m->dur_us, m->lag_us);
}

/**
 * @return The live estimated position: the mid-ramp interpolation while moving,
 *         else the last reported position.
 */
static uint16_t motion_current(int idx)
{
    return s_motion[idx].active ? motion_now(&s_motion[idx]) : wc_get_current(idx);
}

/**
 * Settle shade `idx` at `pos`: report it, persist it, and mark the cover stopped.
 */
static void motion_settle(int idx, uint16_t pos)
{
    wc_set_current(idx, pos);
    motion_persist(idx, pos);
    wc_set_opstatus(idx, WC_OP_STOPPED);
}

static void motion_timer_stop(void)
{
    if (!s_motion_timer_on) return;
    esp_timer_stop(s_motion_timer);
    s_motion_timer_on = false;
}

/**
 * Periodic tick (on the Matter thread): advance every active shade's reported
 * position, retire those that reached target — sending a Somfy MY to physically
 * stop a mid-travel move — and stop the timer once nothing is moving.
 */
static void motion_tick_work(intptr_t)
{
    int64_t now = esp_timer_get_time();
    int active = 0;
    for (int i = 0; i < BLIND_MAX_COUNT; i++) {
        motion_t *m = &s_motion[i];
        if (!m->active) continue;
        if (now - m->start_us >= m->dur_us) {
            m->active = false;
            motion_settle(i, m->target);
            if (m->send_stop) app_rf_submit(i, SOMFY_MY);
        } else {
            wc_set_current(i, wc_motion_lerp(m->from, m->target, now - m->start_us, m->dur_us, m->lag_us));
            active++;
        }
    }
    if (!active) motion_timer_stop();
}

static void motion_timer_cb(void *)
{
    LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(motion_tick_work, 0));
}

static void motion_timer_start(void)
{
    if (s_motion_timer_on) return;
    if (!s_motion_timer) {
        esp_timer_create_args_t a = {};
        a.callback = motion_timer_cb;
        a.name = "wc_motion";
        if (esp_timer_create(&a, &s_motion_timer) != ESP_OK) return;
    }
    esp_timer_start_periodic(s_motion_timer, 250 * 1000);
    s_motion_timer_on = true;
}

/**
 * Start a timed move of shade `idx` to `target`: hold through the direction's
 * startup dead-time `lag_ms`, then ramp the reported position over the fraction
 * of `travel_ms` the distance covers. With no travel time (or nothing to move) it
 * snaps to target — the pre-estimate behaviour. `send_stop` asks for a Somfy MY at
 * the end, used for a mid-travel target the motor would otherwise run past to its
 * end stop. Matter thread only.
 */
static void motion_go(int idx, uint16_t target, uint16_t travel_ms, uint16_t lag_ms, bool send_stop)
{
    uint16_t cur = motion_current(idx);
    if (travel_ms == 0 || target == cur) {
        s_motion[idx].active = false;
        motion_settle(idx, target);
        return;
    }
    motion_t *m = &s_motion[idx];
    m->from      = cur;
    m->target    = target;
    m->start_us  = esp_timer_get_time();
    m->lag_us    = (int64_t)lag_ms * 1000;
    m->dur_us    = wc_motion_dur_us(cur, target, travel_ms, lag_ms);
    m->send_stop = send_stop;
    m->active    = true;
    wc_set_opstatus(idx, target > cur ? WC_OP_CLOSING : WC_OP_OPENING);
    motion_timer_start();
}

/**
 * Freeze a moving shade's estimate where it is now (a mid-travel Stop).
 */
static void motion_stop(int idx)
{
    motion_t *m = &s_motion[idx];
    if (!m->active) return;
    m->active = false;
    motion_settle(idx, motion_now(m));
}

/**
 * Model a Somfy MY, which the motor interprets by context: while moving it stops;
 * while idle it drives to the stored favourite. We only send the frame, so we
 * replicate both here — freeze if we think it is moving, else run a timed move
 * toward `my_pct` (skipped when the favourite is unknown, since we cannot guess
 * it). Matter thread only.
 */
static void motion_my(int idx)
{
    if (s_motion[idx].active) { motion_stop(idx); return; }
    shade_t *s = blind_store_get(idx);
    if (!s || s->my_pct == SHADE_MY_UNSET) return;
    uint16_t target = (uint16_t)s->my_pct * 100;
    uint16_t cur = wc_get_current(idx);
    bool closing = target > cur;
    motion_go(idx, target, closing ? s->down_ms : s->up_ms, closing ? s->down_lag_ms : s->up_lag_ms, false);
}

class SomfyWCDelegate : public WC::Delegate {
public:
    /**
     * Translate a lift movement into a Somfy command and start the timed position
     * estimate. Target above the current estimate closes, below opens; `invert`
     * swaps which Somfy direction that is for reversed installs. A mid-travel
     * target schedules a Somfy MY stop when the estimate reaches it (the motor
     * would otherwise run to its end stop); an end-stop target lets the motor stop
     * itself and is always re-sent so a full open/close can re-zero a drifted
     * estimate.
     */
    CHIP_ERROR HandleMovement(WC::WindowCoveringType type) override
    {
        if (type != WC::WindowCoveringType::Lift) return CHIP_NO_ERROR;
        chip::app::DataModel::Nullable<chip::Percent100ths> tgt;
        if (WC::Attributes::TargetPositionLiftPercent100ths::Get(mEndpoint, tgt)
                != chip::Protocols::InteractionModel::Status::Success || tgt.IsNull())
            return CHIP_NO_ERROR;
        int idx = ep_to_idx(mEndpoint);
        shade_t *s = blind_store_get(idx);
        if (!s) return CHIP_NO_ERROR;
        uint16_t v = tgt.Value();
        uint16_t cur = motion_current(idx);
        bool endstop = (v == 0 || v == 10000);
        if (v == cur && !endstop) return CHIP_NO_ERROR;

        bool closing = (v == cur) ? (v == 10000) : (v > cur);
        uint8_t cmd = (closing != s->invert) ? SOMFY_DOWN : SOMFY_UP;

        s_last_move_us = esp_timer_get_time();
        s_last_move_ep = mEndpoint;
        ESP_LOGI(TAG, "[WC] ep=%u idx=%d lift=%u%% cmd=0x%X", mEndpoint, idx, v / 100, cmd);
        app_rf_submit(idx, cmd);
        motion_go(idx, v, closing ? s->down_ms : s->up_ms, closing ? s->down_lag_ms : s->up_lag_ms, !endstop);
        return CHIP_NO_ERROR;
    }

    /**
     * Handle a genuine user Stop, ignoring the auto-call CHIP emits right after a
     * movement (see WC_STOP_GUARD_US). Sends Somfy MY and models it: a moving
     * shade freezes, an idle one drives to its favourite (the motor's own MY
     * behaviour — see motion_my).
     */
    CHIP_ERROR HandleStopMotion() override
    {
        int64_t since = esp_timer_get_time() - s_last_move_us;
        if (s_last_move_ep == mEndpoint && since < WC_STOP_GUARD_US)
            return CHIP_NO_ERROR;
        int idx = ep_to_idx(mEndpoint);
        ESP_LOGI(TAG, "[WC] ep=%u idx=%d stop -> MY", mEndpoint, idx);
        app_rf_submit(idx, SOMFY_MY);
        motion_my(idx);
        return CHIP_NO_ERROR;
    }
};
static SomfyWCDelegate s_wc_delegates[BLIND_MAX_COUNT];

/**
 * Attach the lift-only WindowCovering device type (Identify/Groups/Scenes/WC
 * plus the lift + position-aware-lift features) to a bare endpoint, binding
 * shade `idx`'s delegate. Seeds current/target lift from the shade's persisted
 * position so the restored estimate is reported at boot. Also adds the Bridged
 * Node device type and a Bridged Device Basic Information NodeLabel set to the
 * shade's name, so a bridge-aware controller (the Aggregator on endpoint 1)
 * shows each cover under its own name instead of the shared product name.
 * Rewrites ConfigStatus after cluster creation because esp-matter persists this
 * attribute and otherwise restores the pre-v0.0.5 non-operational value.
 * Creates the Descriptor cluster explicitly (the plain endpoint::create path
 * skips it) so the endpoint exposes its DeviceTypeList.
 * @return ESP_OK, or the error from the descriptor / window covering / bridged
 *         node cluster setup.
 */
static esp_err_t wc_add_clusters(endpoint_t *ep, int idx)
{
    shade_t *s = blind_store_get(idx);
    uint16_t pos = s ? s->pos : 0;
    cluster::descriptor::config_t desc_cfg;
    if (!cluster::descriptor::create(ep, &desc_cfg, CLUSTER_FLAG_SERVER)) return ESP_FAIL;
    window_covering::config_t wc;
    wc.window_covering.type = 0x00;
    wc.window_covering.config_status =
        chip::to_underlying(WC::ConfigStatus::kOperational) |
        chip::to_underlying(WC::ConfigStatus::kLiftPositionAware);
    wc.window_covering.delegate = &s_wc_delegates[idx];
    wc.window_covering.feature_flags =
        cluster::window_covering::feature::lift::get_id() |
        cluster::window_covering::feature::position_aware_lift::get_id();
    wc.window_covering.features.position_aware_lift.current_position_lift_percent_100ths = nullable<uint16_t>(pos);
    wc.window_covering.features.position_aware_lift.target_position_lift_percent_100ths = nullable<uint16_t>(pos);
    esp_err_t err = window_covering::add(ep, &wc);
    if (err != ESP_OK) return err;
    esp_matter_attr_val_t config_status = esp_matter_bitmap8(wc.window_covering.config_status);
    err = attribute::update(endpoint::get_id(ep), WC::Id, WC::Attributes::ConfigStatus::Id, &config_status);
    if (err != ESP_OK) return err;

    bridged_node::config_t bn;
    err = bridged_node::add(ep, &bn);
    if (err != ESP_OK) return err;
    cluster_t *bdbi = cluster::get(ep, BDBI::Id);
    if (bdbi) {
        char *nm = (s && s->name[0]) ? s->name : (char *)"Shade";
        cluster::bridged_device_basic_information::attribute::create_node_label(bdbi, nm, strlen(nm));
    }
    return ESP_OK;
}

/**
 * Bring shade `idx`'s Matter endpoint online: resume its persisted endpoint id
 * if it has one (stable identity across reboots and removals), otherwise create
 * a fresh id and persist it. Records the endpoint pointer/id, composes it under
 * the Aggregator endpoint (set_parent_endpoint, so the cover appears in the
 * Aggregator's PartsList and a bridge-aware controller groups it as its own
 * device), enables it so the controller sees the new cover, and registers its
 * WindowCovering delegate with CHIP (required for an endpoint created after
 * esp_matter::start(), whose one-shot delegate-init callback has already run).
 * Caller must hold the CHIP stack lock. Does not persist the store.
 * @return true on success.
 */
static bool wc_endpoint_up(int idx)
{
    shade_t *s = blind_store_get(idx);
    if (!s) return false;
    endpoint_t *ep = s->ep_id
        ? endpoint::resume(s_node, ENDPOINT_FLAG_DESTROYABLE, s->ep_id, NULL)
        : NULL;
    if (!ep && s->ep_id) {
        ESP_LOGW(TAG, "shade %d: resume of ep_id %u failed (Matter min_unused counter reset by a factory_reset that kept shades) — assigning a fresh id", idx, s->ep_id);
        s->ep_id = 0;
    }
    if (!ep) ep = endpoint::create(s_node, ENDPOINT_FLAG_DESTROYABLE, NULL);
    if (!ep) { ESP_LOGE(TAG, "shade %d: endpoint create returned NULL", idx); return false; }
    esp_err_t cerr = wc_add_clusters(ep, idx);
    if (cerr != ESP_OK) { ESP_LOGE(TAG, "shade %d: wc clusters failed (0x%x)", idx, cerr); return false; }
    uint16_t agg_id = blind_store_agg_ep();
    endpoint_t *agg = agg_id ? endpoint::get(s_node, agg_id) : NULL;
    if (agg) endpoint::set_parent_endpoint(ep, agg);
    else ESP_LOGW(TAG, "shade %d: no aggregator endpoint — cover will not group under the bridge", idx);
    uint16_t id = endpoint::get_id(ep);
    s->ep_id          = id;
    s_wc_eps[idx]     = ep;
    s_wc_ep_ids[idx]  = id;
    s_wc_delegates[idx].SetEndpoint(id);
    esp_err_t eerr = endpoint::enable(ep);
    if (eerr != ESP_OK) ESP_LOGE(TAG, "shade %d: endpoint enable failed (0x%x)", idx, eerr);
    WC::SetDefaultDelegate(id, &s_wc_delegates[idx]);
    return eerr == ESP_OK;
}

/**
 * Take shade `idx`'s endpoint off Thread by destroying it. The persisted
 * `ep_id` is kept in the store so a later re-enable resumes the same identity.
 * Caller must hold the CHIP stack lock.
 */
static void wc_endpoint_down(int idx)
{
    if (!s_wc_eps[idx]) return;
    endpoint::destroy(s_node, s_wc_eps[idx]);
    s_wc_eps[idx]    = NULL;
    s_wc_ep_ids[idx] = 0;
}

static bool s_diag_logs = true;

/**
 * Gate the chatty Thread (OpenThread) and Matter (CHIP) diagnostic logs. `on`
 * keeps them at INFO/detail — wanted while bringing an un-onboarded device up;
 * off drops to warnings/errors so a commissioned device runs quiet. Driven at
 * boot from the commissioning state and by the `log` console command.
 */
static void set_diag_logs(bool on)
{
    if (esp_openthread_lock_acquire(portMAX_DELAY)) {
        otLoggingSetLevel(on ? OT_LOG_LEVEL_INFO : OT_LOG_LEVEL_WARN);
        esp_openthread_lock_release();
    }
#if CONFIG_CHIP_LOG_FILTERING
    chip::Logging::SetLogFilter(on ? chip::Logging::kLogCategory_Detail
                                   : chip::Logging::kLogCategory_Error);
#endif
}

#define PRODUCT_URL "https://lenoxys.github.io/somfy-thread/"

/**
 * Publish PRODUCT_URL as the Basic Information ProductURL (the configurator,
 * which also flashes updates). esp-matter only serves this optional attribute
 * when it exists on endpoint 0 (basic_information integration IsAttrEnabled);
 * its value is then read from the device-instance-info provider, which on ESP32
 * is the chip-factory/product-url NVS key (GenericDeviceInstanceInfoProvider).
 * Call after node::create and before esp_matter::start.
 */
static void set_product_url(void)
{
    nvs_handle_t h;
    if (nvs_open("chip-factory", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "product-url", PRODUCT_URL);
        nvs_commit(h);
        nvs_close(h);
    }
    cluster_t *bi = cluster::get(endpoint::get(s_node, 0), chip::app::Clusters::BasicInformation::Id);
    if (bi) cluster::basic_information::attribute::create_product_url(bi, (char *)PRODUCT_URL, strlen(PRODUCT_URL));
}

/**
 * Bring the Aggregator endpoint online (the device type that makes this node a
 * bridge). Resumes its persisted id if it has one, else creates a fresh id and
 * persists it. Home Assistant only treats the node as a bridge — and so shows
 * each cover under its own NodeLabel instead of the shared product name — when
 * the Aggregator sits on endpoint 1, which happens when this runs first on a
 * node whose endpoint-id counter is fresh (right after a factory reset). If it
 * lands elsewhere we log a warning; a `reset` + reboot re-places it at 1. Caller
 * must hold the CHIP stack lock.
 */
static void aggregator_up(void)
{
    uint16_t id = blind_store_agg_ep();
    aggregator::config_t cfg;
    endpoint_t *ep = id ? endpoint::resume(s_node, ENDPOINT_FLAG_NONE, id, NULL) : NULL;
    if (ep) {
        cluster::descriptor::create(ep, &cfg.descriptor, CLUSTER_FLAG_SERVER);
        aggregator::add(ep, &cfg);
    } else {
        ep = aggregator::create(s_node, &cfg, ENDPOINT_FLAG_NONE, NULL);
    }
    if (!ep) { ESP_LOGE(TAG, "aggregator endpoint failed"); return; }
    uint16_t got = endpoint::get_id(ep);
    if (got != id) blind_store_set_agg_ep(got);
    endpoint::enable(ep);
    if (got != 1)
        ESP_LOGW(TAG, "aggregator at ep %u (not 1) — controller will not treat this node as a bridge; run `reset` then reboot to place it at ep 1", got);
}

/**
 * After esp_matter::start(), bring up the Aggregator first (so it claims the low
 * endpoint id / endpoint 1 when the counter is fresh), then resume+enable an
 * endpoint for every used, enabled shade so covers reappear with their stable
 * ids. Persists once at the end in case any shade had no id yet (first-ever
 * expose). Endpoint lifecycle ops must not race the Matter thread, so this and
 * every console path that adds/removes an endpoint hold ScopedChipStackLock
 * (blocks until acquired; skips the release on a re-entrant call).
 */
static void restore_endpoints(void)
{
    esp_matter::lock::ScopedChipStackLock guard(portMAX_DELAY);
    aggregator_up();
    int n = 0;
    for (int i = 0; i < BLIND_MAX_COUNT; i++) {
        shade_t *s = blind_store_get(i);
        if (!s->addr || !s->enabled) continue;
        if (wc_endpoint_up(i)) n++;
        else ESP_LOGW(TAG, "shade %d endpoint restore failed", i);
    }
    blind_store_save();
    ESP_LOGI(TAG, "restored %d shade endpoint(s)", n);
}

/**
 * @return The Matter QR-code payload string, or "" if it cannot be generated.
 */
static const char *app_matter_qr(void)
{
    static char qr[chip::QRCodeBasicSetupPayloadGenerator::kMaxQRCodeBase38RepresentationLength + 1] = {0};
    chip::MutableCharSpan span(qr);
    if (::GetQRCode(span, chip::RendezvousInformationFlag::kBLE) == CHIP_NO_ERROR) return qr;
    return "";
}

/**
 * @return The Matter manual pairing code, or "" if it cannot be generated.
 */
static const char *app_matter_manual(void)
{
    static char code[chip::kManualSetupLongCodeCharLength + 1] = {0};
    chip::MutableCharSpan span(code);
    if (::GetManualPairingCode(span, chip::RendezvousInformationFlag::kBLE) == CHIP_NO_ERROR) return code;
    return "";
}

static void open_cw_work(intptr_t)
{
    auto &cwm = chip::Server::GetInstance().GetCommissioningWindowManager();
    if (!cwm.IsCommissioningWindowOpen())
        LogErrorOnFailure(cwm.OpenBasicCommissioningWindow(chip::System::Clock::Seconds16(15 * 60)));
}

/**
 * @return The number of Matter fabrics the device is commissioned to (0 = not
 *         yet paired). Lets the web branch initial pairing vs adding another
 *         ecosystem. Read directly like app_matter_qr/manual (console thread).
 */
static int app_matter_fabric_count(void)
{
    return chip::Server::GetInstance().GetFabricTable().FabricCount();
}

/**
 * @return The OpenThread device role as an int (otDeviceRole): 0 disabled,
 *         1 detached, 2 child, 3 router, 4 leader. >= 2 means attached to the
 *         mesh. Lets the web show the Thread layer distinctly from Matter
 *         fabrics — the two are separate (a fabric is a Matter admin; Thread is
 *         the 802.15.4 network the device joins). -1 when the OpenThread lock
 *         stays busy past 100 ms (role unknown, not detached).
 */
static int app_thread_role(void)
{
    int role = -1;
    if (esp_openthread_lock_acquire(pdMS_TO_TICKS(100))) {
        otInstance *inst = esp_openthread_get_instance();
        if (inst) role = (int) otThreadGetDeviceRole(inst);
        esp_openthread_lock_release();
    }
    return role;
}

#define DIAG_NS           "diag"
#define DIAG_HIST_LEN     8
#define DIAG_SAVE_MIN_MS  (60 * 1000)
#define DIAG_SAVE_MAX_MS  (5 * 60 * 1000)

/**
 * One boot in the persisted diagnostic history: the esp_reset_reason_t that
 * started it, how long it ran (minutes, as of the last checkpoint), how many
 * times the steady fabric + Thread state was lost, and how many polls found the
 * OpenThread lock busy past app_thread_role's 100 ms wait.
 */
typedef struct {
    uint32_t up_min;
    uint16_t drops;
    uint16_t busy;
    uint8_t  reason;
} diag_boot_t;

static uint32_t    s_diag_boots;
static diag_boot_t s_diag_hist[DIAG_HIST_LEN];

/**
 * Write the boot counter and history to the `diag` NVS namespace.
 */
static void diag_save(void)
{
    nvs_handle_t h;
    if (nvs_open(DIAG_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, "boots", s_diag_boots);
    nvs_set_blob(h, "hist", s_diag_hist, sizeof(s_diag_hist));
    nvs_commit(h);
    nvs_close(h);
}

/**
 * Load the persisted history, push a new entry for this boot with its reset
 * reason, and save. Runs once at boot, after NVS is initialised.
 */
static void diag_boot(void)
{
    nvs_handle_t h;
    if (nvs_open(DIAG_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_diag_hist);
        nvs_get_u32(h, "boots", &s_diag_boots);
        if (nvs_get_blob(h, "hist", s_diag_hist, &len) != ESP_OK || len != sizeof(s_diag_hist))
            memset(s_diag_hist, 0, sizeof(s_diag_hist));
        nvs_close(h);
    }
    memmove(&s_diag_hist[1], &s_diag_hist[0], sizeof(s_diag_hist) - sizeof(s_diag_hist[0]));
    s_diag_hist[0] = {};
    s_diag_hist[0].reason = (uint8_t) esp_reset_reason();
    s_diag_boots++;
    diag_save();
}

/**
 * @return Short name for an esp_reset_reason_t value, "unknown" otherwise.
 */
static const char *reset_reason_name(uint8_t r)
{
    switch ((esp_reset_reason_t) r) {
    case ESP_RST_POWERON:    return "poweron";
    case ESP_RST_EXT:        return "ext";
    case ESP_RST_SW:         return "sw";
    case ESP_RST_PANIC:      return "panic";
    case ESP_RST_INT_WDT:    return "int_wdt";
    case ESP_RST_TASK_WDT:   return "task_wdt";
    case ESP_RST_WDT:        return "wdt";
    case ESP_RST_DEEPSLEEP:  return "deepsleep";
    case ESP_RST_BROWNOUT:   return "brownout";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_PWR_GLITCH: return "pwr_glitch";
    default:                 return "unknown";
    }
}

/**
 * @return True for resets that mean a fault (crash, watchdog, supply dip) rather
 *         than a power-up or a requested restart.
 */
static bool reset_reason_abnormal(esp_reset_reason_t r)
{
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT ||
           r == ESP_RST_WDT || r == ESP_RST_BROWNOUT || r == ESP_RST_PWR_GLITCH;
}

#define STATUS_LED_PERIOD_MS    250
#define STATUS_LED_GREEN_OFF_MS (5 * 60 * 1000)
#define STATUS_LED_LEVEL        16
#define STATUS_LED_BOOT_MS      1000
#define STATUS_LED_FAULT_FLASHES 10
#define STATUS_LED_FAULT_MS     150

/**
 * Onboarding status on the on-board RGB LED, polled every STATUS_LED_PERIOD_MS
 * from the same state `mstat` reports, first match wins: white = RF disabled
 * (CC1101 absent); red = unpaired with the commissioning window closed (`pair`
 * reopens it); blinking blue = window open, nothing joined yet; blinking violet
 * = on the Thread mesh but no Matter fabric; blinking yellow = Matter fabric but
 * not on the Thread mesh; green = both. After STATUS_LED_GREEN_OFF_MS of steady
 * green the LED goes dark; leaving green shows the status again. Uses the second
 * RMT TX channel (somfy_rts holds the first).
 * Every boot first shows cyan for STATUS_LED_BOOT_MS, or red/white alternating
 * after a fault reset (reset_reason_abnormal), so a reboot is visible. The same
 * poll counts drops and busy reads into this boot's diag entry and checkpoints
 * it to NVS: within DIAG_SAVE_MIN_MS of a change, else every DIAG_SAVE_MAX_MS.
 */
static void status_led_task(void *)
{
    led_strip_config_t cfg = {};
    cfg.strip_gpio_num = BOARD_PIN_STATUS_LED;
    cfg.max_leds = 1;
    cfg.led_model = LED_MODEL_WS2812;
    cfg.color_component_format = BOARD_STATUS_LED_FMT;
    led_strip_rmt_config_t rmt = {};
    led_strip_handle_t led;
    if (led_strip_new_rmt_device(&cfg, &rmt, &led) != ESP_OK) {
        ESP_LOGW(TAG, "status LED init failed");
        vTaskDelete(NULL);
    }
    if (reset_reason_abnormal(esp_reset_reason())) {
        for (int i = 0; i < STATUS_LED_FAULT_FLASHES; i++) {
            uint8_t w = (i & 1) ? STATUS_LED_LEVEL : 0;
            led_strip_set_pixel(led, 0, STATUS_LED_LEVEL, w, w);
            led_strip_refresh(led);
            vTaskDelay(pdMS_TO_TICKS(STATUS_LED_FAULT_MS));
        }
    } else {
        led_strip_set_pixel(led, 0, 0, STATUS_LED_LEVEL, STATUS_LED_LEVEL);
        led_strip_refresh(led);
        vTaskDelay(pdMS_TO_TICKS(STATUS_LED_BOOT_MS));
    }
    int green_ms = 0;
    bool phase = false;
    int last_role = 0;
    bool was_green = false, dirty = false;
    int64_t saved_ms = 0;
    for (;;) {
        diag_boot_t *d = &s_diag_hist[0];
        bool fabric = app_matter_fabric_count() > 0;
        int role = app_thread_role();
        if (role < 0) {
            role = last_role;
            if (d->busy < UINT16_MAX) d->busy++;
            dirty = true;
        }
        last_role = role;
        bool thread = role >= OT_DEVICE_ROLE_CHILD;
        if (was_green && !(fabric && thread)) {
            if (d->drops < UINT16_MAX) d->drops++;
            dirty = true;
        }
        was_green = fabric && thread;
        int64_t now_ms = esp_timer_get_time() / 1000;
        d->up_min = (uint32_t) (now_ms / 60000);
        if (now_ms - saved_ms >= (dirty ? DIAG_SAVE_MIN_MS : DIAG_SAVE_MAX_MS)) {
            diag_save();
            saved_ms = now_ms;
            dirty = false;
        }
        bool win = chip::Server::GetInstance().GetCommissioningWindowManager().IsCommissioningWindowOpen();
        uint8_t r = 0, g = 0, b = 0;
        phase = !phase;
        if (!fabric || !thread) green_ms = 0;
        if (!s_rf_ok) { r = g = b = STATUS_LED_LEVEL; }
        else if (fabric && thread) {
            if (green_ms < STATUS_LED_GREEN_OFF_MS) { g = STATUS_LED_LEVEL; green_ms += STATUS_LED_PERIOD_MS; }
        }
        else if (thread) { if (phase) { r = STATUS_LED_LEVEL; b = STATUS_LED_LEVEL; } }
        else if (fabric) { if (phase) { r = STATUS_LED_LEVEL; g = STATUS_LED_LEVEL; } }
        else if (win) { if (phase) b = STATUS_LED_LEVEL; }
        else r = STATUS_LED_LEVEL;
        led_strip_set_pixel(led, 0, r, g, b);
        led_strip_refresh(led);
        vTaskDelay(pdMS_TO_TICKS(STATUS_LED_PERIOD_MS));
    }
}

/**
 * Reset Matter + Thread and reboot, on the Matter thread. When `full`, also wipe
 * the Somfy store (shades, links, radio) first — esp_matter's reset only clears
 * CHIP's own namespaces, leaving ours intact otherwise.
 */
static void factory_reset_work(intptr_t full)
{
    if (full) blind_store_factory_erase();
    esp_matter::factory_reset();
}

/**
 * Parse a command word into a somfy_cmd; "stop" is an alias for MY.
 * @return The command byte, or 0 if unrecognised.
 */
static uint8_t parse_cmd(const char *s)
{
    if (!strcasecmp(s, "up"))   return SOMFY_UP;
    if (!strcasecmp(s, "down")) return SOMFY_DOWN;
    if (!strcasecmp(s, "my") || !strcasecmp(s, "stop")) return SOMFY_MY;
    if (!strcasecmp(s, "prog")) return SOMFY_PROG;
    return 0;
}

/**
 * Print the whole shade table as a JSON array on one line. This is what `list`
 * and `export` emit, and what the WebSerial page parses for display and backup.
 * `live` reports the mid-ramp estimate for a shade that is currently moving (so
 * the page can poll `list` and watch a linked-remote press animate); `export`
 * passes false to keep backups on the settled position. The motion fields are
 * read without the CHIP lock — a torn read only blips one poll of a display %.
 */
static void print_shades_json(bool live)
{
    printf("[");
    bool first = true;
    for (int i = 0; i < BLIND_MAX_COUNT; i++) {
        if (!blind_store_used(i)) continue;
        shade_t *s = blind_store_get(i);
        char nm[sizeof(s->name) * 6 + 1];
        json_escape(s->name, nm, sizeof(nm));
        uint16_t pos = (live && s_motion[i].active) ? motion_now(&s_motion[i]) : s->pos;
        printf("%s{\"idx\":%d,\"name\":\"%s\",\"addr\":\"%06lX\",\"rolling\":%u,\"on\":%s,\"remote\":%s,\"link\":\"%06lX\",\"up_ms\":%u,\"down_ms\":%u,\"my\":%d,\"invert\":%s,\"up_lag\":%u,\"down_lag\":%u,\"pos\":%u}",
               first ? "" : ",", i, nm, (unsigned long)s->addr, s->rolling,
               s->enabled ? "true" : "false", s->remote ? "true" : "false",
               (unsigned long)blind_store_link_addr(i),
               s->up_ms, s->down_ms, s->my_pct, s->invert ? "true" : "false",
               s->up_lag_ms, s->down_lag_ms, pos);
        first = false;
    }
    printf("]\n");
}

static int cmd_list(int, char **) { print_shades_json(true); return 0; }

/**
 * Parse argv[1] as a shade index into `*idx`.
 * @return The shade, or NULL (after printing "ERR bad idx") if the slot is unused.
 */
static shade_t *arg_shade(char **argv, int *idx)
{
    *idx = atoi(argv[1]);
    if (blind_store_used(*idx)) return blind_store_get(*idx);
    printf("ERR bad idx\n");
    return NULL;
}

/**
 * Join argv[from..argc) with single spaces into `dst` (size `n`), truncating.
 */
static void join_args(char *dst, size_t n, int argc, char **argv, int from)
{
    dst[0] = 0;
    for (int i = from; i < argc; i++) {
        if (i > from) strncat(dst, " ", n - strlen(dst) - 1);
        strncat(dst, argv[i], n - strlen(dst) - 1);
    }
}

static void rx_motion_work(intptr_t arg);

static int cmd_tx(int argc, char **argv)
{
    if (argc < 3) { printf("ERR usage: tx <idx> <up|down|my|stop|prog>\n"); return 1; }
    int idx = atoi(argv[1]);
    uint8_t cmd = parse_cmd(argv[2]);
    if (!blind_store_used(idx) || !cmd) { printf("ERR bad idx/cmd\n"); return 1; }
    app_rf_submit(idx, cmd);
    if (cmd == SOMFY_UP || cmd == SOMFY_DOWN || cmd == SOMFY_MY)
        LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(rx_motion_work, ((intptr_t)idx << 8) | cmd));
    printf("OK\n");
    return 0;
}

/**
 * Push shade `idx`'s current name into its live Bridged Device Basic Information
 * NodeLabel so a controller reflects a rename without waiting for a reboot.
 * Runs on the Matter thread (scheduled from the console). No-op if the endpoint
 * is not up.
 */
static void name_update_work(intptr_t arg)
{
    int idx = (int)arg;
    shade_t *s = blind_store_get(idx);
    if (!s || !s_wc_ep_ids[idx]) return;
    esp_matter_attr_val_t val = esp_matter_char_str(s->name, strlen(s->name));
    attribute::update(s_wc_ep_ids[idx], BDBI::Id, BDBI::Attributes::NodeLabel::Id, &val);
}

/**
 * `name <idx> <text...>` — set a shade's display name, joining the remaining
 * arguments with spaces so multi-word names work.
 */
static int cmd_name(int argc, char **argv)
{
    if (argc < 3) { printf("ERR usage: name <idx> <text>\n"); return 1; }
    int idx;
    shade_t *s = arg_shade(argv, &idx);
    if (!s) return 1;
    join_args(s->name, sizeof(s->name), argc, argv, 2);
    blind_store_save();
    if (s_wc_ep_ids[idx])
        LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(name_update_work, (intptr_t)idx));
    printf("OK\n");
    return 0;
}

/**
 * `freq` prints the device-wide carrier frequency; `freq <mhz>` sets it. The
 * frequency is a single radio setting shared by every shade (EU Somfy RTS
 * motors all use the 433 band), so there is no per-shade index. Setting it also
 * live-retunes the radio and re-arms RX, so the web wizard can sweep the band
 * and listen for a remote at each step.
 */
static int cmd_freq(int argc, char **argv)
{
    if (argc < 2) { printf("%.3f\n", blind_store_freq()); return 0; }
    float f = strtof(argv[1], NULL);
    if (f < BOARD_FREQ_MIN_MHZ || f > BOARD_FREQ_MAX_MHZ) { printf("ERR freq out of band\n"); return 1; }
    blind_store_set_freq(f);
    if (s_rf_ok) { cc1101_set_frequency(&s_cc, f); somfy_rx_resume(); }
    printf("OK\n");
    return 0;
}

static int cmd_addr(int argc, char **argv)
{
    if (argc < 3) { printf("ERR usage: addr <idx> <hex24>\n"); return 1; }
    int idx;
    shade_t *s = arg_shade(argv, &idx);
    if (!s) return 1;
    s->addr = (uint32_t)strtoul(argv[2], NULL, 16) & 0xFFFFFF;
    blind_store_save();
    printf("OK\n");
    return 0;
}

static int cmd_roll(int argc, char **argv)
{
    if (argc < 3) { printf("ERR usage: roll <idx> <value>\n"); return 1; }
    int idx;
    shade_t *s = arg_shade(argv, &idx);
    if (!s) return 1;
    s->rolling = (uint16_t)strtoul(argv[2], NULL, 10);
    blind_store_save();
    printf("OK\n");
    return 0;
}

/**
 * `pos <idx> <up_ms> <down_ms> [my_pct 0-100|255] [invert 0|1] [up_lag_ms] [down_lag_ms]`
 * — set the position-estimate parameters. `up_ms`/`down_ms` are the
 * full-open/full-close travel times (0 = snap to target instead of estimating);
 * `my_pct` is our copy of the motor's favourite position (255 = unknown); `invert`
 * swaps open/close for reversed installs; `up_lag_ms`/`down_lag_ms` are the
 * per-direction startup dead-times before the shade visibly moves. Omitted
 * trailing args are left unchanged.
 */
static int cmd_pos(int argc, char **argv)
{
    if (argc < 4) { printf("ERR usage: pos <idx> <up_ms> <down_ms> [my_pct] [invert] [up_lag_ms] [down_lag_ms]\n"); return 1; }
    int idx;
    shade_t *s = arg_shade(argv, &idx);
    if (!s) return 1;
    s->up_ms   = (uint16_t)strtoul(argv[2], NULL, 10);
    s->down_ms = (uint16_t)strtoul(argv[3], NULL, 10);
    if (argc >= 5) s->my_pct = (uint8_t)strtoul(argv[4], NULL, 10);
    if (argc >= 6) s->invert = atoi(argv[5]) != 0;
    if (argc >= 7) s->up_lag_ms   = (uint16_t)strtoul(argv[6], NULL, 10);
    if (argc >= 8) s->down_lag_ms = (uint16_t)strtoul(argv[7], NULL, 10);
    blind_store_save();
    printf("OK\n");
    return 0;
}

/**
 * `add [hexaddr] [rolling] [name...]` — register a shade in the first free slot
 * and bring its Matter endpoint online. With no address the firmware invents a
 * MAC-derived one (the PROG "add a motor without a remote" path); rolling
 * defaults to 1. An explicit address marks the shade remote-linked (cloned from
 * a physical remote); the invented-address path leaves it PROG-paired. Prints
 * `OK <idx>` or an error, and rolls the slot back if the endpoint could not be
 * created.
 */
static int cmd_add(int argc, char **argv)
{
    uint32_t addr    = (argc >= 2) ? (uint32_t)strtoul(argv[1], NULL, 16) & 0xFFFFFF
                                   : blind_store_gen_addr();
    uint16_t rolling = (argc >= 3) ? (uint16_t)strtoul(argv[2], NULL, 10) : 1;
    char name[16];
    join_args(name, sizeof(name), argc, argv, 3);
    int idx = blind_store_add(addr, rolling, name[0] ? name : NULL);
    if (idx < 0) { printf("ERR full\n"); return 1; }
    esp_matter::lock::ScopedChipStackLock guard(portMAX_DELAY);
    if (!wc_endpoint_up(idx)) { blind_store_remove(idx); printf("ERR endpoint\n"); return 1; }
    blind_store_get(idx)->remote = (argc >= 2);
    blind_store_save();
    printf("OK %d\n", idx);
    return 0;
}

/**
 * `remove <idx>` — take the shade's endpoint off Thread and free its slot.
 */
static int cmd_remove(int argc, char **argv)
{
    if (argc < 2) { printf("ERR usage: remove <idx>\n"); return 1; }
    int idx;
    if (!arg_shade(argv, &idx)) return 1;
    {
        esp_matter::lock::ScopedChipStackLock guard(portMAX_DELAY);
        wc_endpoint_down(idx);
    }
    blind_store_remove(idx);
    printf("OK\n");
    return 0;
}

/**
 * `link <idx> <hexaddr>` — associate a physical Somfy remote we only listen for,
 * so pressing that wall remote mirrors the shade's position. Never transmitted
 * as; the shade keeps its own address for TX. `link <idx> 0` clears it.
 */
static int cmd_link(int argc, char **argv)
{
    if (argc < 3) { printf("ERR usage: link <idx> <hexaddr>\n"); return 1; }
    int idx;
    if (!arg_shade(argv, &idx)) return 1;
    blind_store_set_link(idx, (uint32_t)strtoul(argv[2], NULL, 16));
    printf("OK\n");
    return 0;
}

/**
 * `on <idx> <0|1>` — the exposure switch. 1 resumes the shade's endpoint on
 * Thread (same stable id); 0 destroys it, keeping the persisted id for a later
 * re-enable. No-op if already in the requested state.
 */
static int cmd_on(int argc, char **argv)
{
    if (argc < 3) { printf("ERR usage: on <idx> <0|1>\n"); return 1; }
    int idx;
    shade_t *s = arg_shade(argv, &idx);
    if (!s) return 1;
    bool on = atoi(argv[2]) != 0;
    if (on == s->enabled) { printf("OK\n"); return 0; }
    esp_matter::lock::ScopedChipStackLock guard(portMAX_DELAY);
    if (on) { if (!wc_endpoint_up(idx)) { printf("ERR endpoint\n"); return 1; } }
    else    { wc_endpoint_down(idx); }
    s->enabled = on;
    blind_store_save();
    printf("OK\n");
    return 0;
}

/**
 * Print radio status as one-line JSON: whether the CC1101 is present (so RF
 * works at all) and the current device-wide carrier frequency. The web wizard
 * gates the shade step on `rf` — no point configuring shades a dead radio can't
 * drive.
 */
static int cmd_radio(int, char **)
{
    printf("{\"rf\":%s,\"freq\":%.3f", s_rf_ok ? "true" : "false", blind_store_freq());
    if (s_rf_ok) printf(",\"rssi\":%d", cc1101_rssi_dbm(&s_cc));
    printf(",\"power\":%u,\"power_opts\":[", blind_store_tx_power());
    for (int i = 0; i < CC1101_TX_POWER_COUNT; i++) printf("%s%d", i ? "," : "", cc1101_tx_power_dbm[i]);
    printf("],\"rxbw\":%u,\"rxbw_opts\":[", blind_store_rxbw());
    for (int i = 0; i < CC1101_RXBW_COUNT; i++) printf("%s%u", i ? "," : "", cc1101_rxbw_khz[i]);
    printf("]}\n");
    return 0;
}

/**
 * Get/set the device-wide TX power by index into the CC1101 power table. A tuning
 * knob for range vs. regulatory headroom; applied live and persisted.
 */
static int cmd_power(int argc, char **argv)
{
    if (argc < 2) { printf("%u\n", blind_store_tx_power()); return 0; }
    int idx = atoi(argv[1]);
    if (idx < 0 || idx >= CC1101_TX_POWER_COUNT) { printf("ERR power idx 0..%d\n", CC1101_TX_POWER_COUNT - 1); return 1; }
    blind_store_set_tx_power((uint8_t)idx);
    if (s_rf_ok) cc1101_set_power(&s_cc, (uint8_t)idx);
    printf("OK\n");
    return 0;
}

/**
 * Get/set the device-wide RX bandwidth by index into the CC1101 bandwidth table.
 * Applied live (re-enters RX) and persisted; trades sensitivity for selectivity.
 */
static int cmd_rxbw(int argc, char **argv)
{
    if (argc < 2) { printf("%u\n", blind_store_rxbw()); return 0; }
    int idx = atoi(argv[1]);
    if (idx < 0 || idx >= CC1101_RXBW_COUNT) { printf("ERR rxbw idx 0..%d\n", CC1101_RXBW_COUNT - 1); return 1; }
    blind_store_set_rxbw((uint8_t)idx);
    if (s_rf_ok) { cc1101_set_rxbw(&s_cc, (uint8_t)idx); somfy_rx_resume(); }
    printf("OK\n");
    return 0;
}

/**
 * Read, write, or dump CC1101 registers for on-air RF tuning. `reg` alone prints
 * the modem/AGC registers that govern OOK idle-noise behaviour; `reg <hex>`
 * reads one; `reg <hex> <hex>` writes one and re-enters RX so the change applies
 * live. A bring-up calibration knob: the demodulator's response to the real
 * antenna and band noise can only be tuned against the physical setup.
 */
static int cmd_reg(int argc, char **argv)
{
    if (!s_rf_ok) { printf("no radio\n"); return 1; }
    static const uint8_t dump[] = {0x10, 0x11, 0x12, 0x15, 0x1B, 0x1C, 0x1D,
                                   0x21, 0x23, 0x24, 0x25};
    if (argc < 2) {
        for (size_t i = 0; i < sizeof(dump); i++)
            printf("0x%02X=0x%02X\n", dump[i], cc1101_read_reg(&s_cc, dump[i]));
        return 0;
    }
    uint8_t a = (uint8_t)strtoul(argv[1], NULL, 16);
    if (argc >= 3) {
        cc1101_write_reg(&s_cc, a, (uint8_t)strtoul(argv[2], NULL, 16));
        somfy_rx_resume();
    }
    printf("0x%02X=0x%02X\n", a, cc1101_read_reg(&s_cc, a));
    return 0;
}

/**
 * Serial console contract version. Bump whenever a command is added, removed, or
 * its input/output changes in a way an older configuration site cannot handle.
 * The site refuses to configure a board whose proto is below the one it targets.
 */
#define SOMFY_PROTO 11

static int cmd_version(int, char **) { printf("somfy-thread %s proto %d\n", esp_app_get_description()->version, SOMFY_PROTO); return 0; }
static int cmd_export(int, char **) { print_shades_json(false); return 0; }
static int cmd_qr(int, char **)     { printf("%s\n", app_matter_qr()); return 0; }
static int cmd_pair(int, char **)   { LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(open_cw_work, 0)); printf("%s\n", app_matter_manual()); return 0; }
static int cmd_mstat(int, char **)  { printf("{\"fabrics\":%d,\"thread\":%d,\"win\":%d}\n", app_matter_fabric_count(), app_thread_role(), chip::Server::GetInstance().GetCommissioningWindowManager().IsCommissioningWindowOpen() ? 1 : 0); return 0; }

/**
 * Print one JSON object per commissioned Matter fabric: table `idx`, the admin's
 * `vendor` id (who commissioned it), and `fabric` id. Lets the web tell "two
 * different ecosystems" (distinct vendors) from "the same admin twice" (a
 * duplicate left by a failed/retried commission) — which the bare `mstat` count
 * cannot. Vendor id is a number here; the site never brands it.
 */
static int cmd_fabrics(int, char **)
{
    printf("[");
    bool first = true;
    for (const auto &fb : chip::Server::GetInstance().GetFabricTable()) {
        printf("%s{\"idx\":%u,\"vendor\":%u,\"fabric\":\"%016llX\"}",
               first ? "" : ",", (unsigned) fb.GetFabricIndex(), (unsigned) fb.GetVendorId(),
               (unsigned long long) fb.GetFabricId());
        first = false;
    }
    printf("]\n");
    return 0;
}
static int cmd_reset(int, char **)   { printf("OK resetting\n"); LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(factory_reset_work, 0)); return 0; }
static int cmd_factory(int, char **) { printf("OK factory\n");   LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(factory_reset_work, 1)); return 0; }
static int cmd_reboot(int, char **)  { printf("OK rebooting\n"); esp_restart(); return 0; }
/**
 * `diag [clear]` — print the boot counter and the last DIAG_HIST_LEN boots
 * (newest first, entry 0 is this boot) as JSON; `clear` keeps only this boot.
 */
static int cmd_diag(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "clear")) {
        s_diag_boots = 1;
        memset(&s_diag_hist[1], 0, sizeof(s_diag_hist) - sizeof(s_diag_hist[0]));
        diag_save();
    }
    int n = s_diag_boots < DIAG_HIST_LEN ? (int) s_diag_boots : DIAG_HIST_LEN;
    printf("{\"boots\":%lu,\"hist\":[", (unsigned long) s_diag_boots);
    for (int i = 0; i < n; i++) {
        const diag_boot_t *b = &s_diag_hist[i];
        printf("%s{\"reason\":\"%s\",\"rst\":%u,\"up_min\":%lu,\"drops\":%u,\"busy\":%u}", i ? "," : "",
               reset_reason_name(b->reason), (unsigned) b->reason, (unsigned long) b->up_min,
               (unsigned) b->drops, (unsigned) b->busy);
    }
    printf("]}\n");
    return 0;
}
static int cmd_log(int argc, char **argv)
{
    if (argc >= 2) { s_diag_logs = atoi(argv[1]) != 0; set_diag_logs(s_diag_logs); }
    printf("{\"log\":%d}\n", s_diag_logs ? 1 : 0);
    return 0;
}

/**
 * Register the serial console commands that form the WebSerial contract.
 */
static void register_console(void)
{
    const esp_console_cmd_t cmds[] = {
        {"version","Print firmware id and version",          NULL, &cmd_version, NULL},
        {"log",    "log [0|1] — get/set Thread+Matter diagnostic logging", NULL, &cmd_log, NULL},
        {"radio",  "Print radio status (rf, freq, rssi, power, rxbw + options) as JSON", NULL, &cmd_radio, NULL},
        {"list",   "List shades as JSON",                    NULL, &cmd_list,   NULL},
        {"add",    "add [hexaddr] [rolling] [name...] — register a shade", NULL, &cmd_add, NULL},
        {"remove", "remove <idx> — delete a shade",          NULL, &cmd_remove, NULL},
        {"on",     "on <idx> <0|1> — expose shade over Thread", NULL, &cmd_on,  NULL},
        {"link",   "link <idx> <hexaddr> — monitor a physical remote (0 clears)", NULL, &cmd_link,   NULL},
        {"tx",     "tx <idx> <up|down|my|stop|prog>",        NULL, &cmd_tx,     NULL},
        {"name",   "name <idx> <text>",                      NULL, &cmd_name,   NULL},
        {"freq",   "freq [mhz] — get/set device radio frequency", NULL, &cmd_freq, NULL},
        {"power",  "power [idx] — get/set TX power (index into radio power_opts)", NULL, &cmd_power, NULL},
        {"rxbw",   "rxbw [idx] — get/set RX bandwidth (index into radio rxbw_opts)", NULL, &cmd_rxbw, NULL},
        {"reg",    "reg [hexaddr] [hexval] — dump/read/write CC1101 registers", NULL, &cmd_reg, NULL},
        {"addr",   "addr <idx> <hex24>",                     NULL, &cmd_addr,   NULL},
        {"roll",   "roll <idx> <value>",                     NULL, &cmd_roll,   NULL},
        {"pos",    "pos <idx> <up_ms> <down_ms> [my_pct] [invert] [up_lag_ms] [down_lag_ms]", NULL, &cmd_pos, NULL},
        {"export", "Dump full shade table (backup) as JSON", NULL, &cmd_export, NULL},
        {"qr",     "Print Matter QR payload",                NULL, &cmd_qr,     NULL},
        {"pair",   "Open commissioning window, print code",  NULL, &cmd_pair,   NULL},
        {"mstat",  "Matter status (fabric count, thread role, window) as JSON", NULL, &cmd_mstat, NULL},
        {"fabrics","List commissioned fabrics (idx, vendor, fabric id) as JSON", NULL, &cmd_fabrics, NULL},
        {"reset",  "Reset Matter+Thread (keeps shades) and reboot", NULL, &cmd_reset,  NULL},
        {"factory","Full factory reset: erase shades + Matter+Thread, reboot", NULL, &cmd_factory, NULL},
        {"reboot", "Reboot the device (no data change)",     NULL, &cmd_reboot, NULL},
        {"diag",   "diag [clear] — boot count + last boots (reset reason, uptime, drops) as JSON", NULL, &cmd_diag, NULL},
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
        esp_console_cmd_register(&cmds[i]);
}

#define CONSOLE_HOST_POLL_MS 5000

/**
 * Start the serial console only once a USB host is present, polled every
 * CONSOLE_HOST_POLL_MS. Without one, the
 * USB-Serial-JTAG VFS read fails at once with EIO (usb_serial_jtag_vfs.c,
 * usb_serial_jtag_is_connected), and esp-matter's shell loop
 * (MainLoopESP32.cpp Engine::RunMainLoop) retries linenoise with no delay in a
 * priority-5 task, starving the LED task and slowing Matter/Thread. Seen on a
 * USB charger: LED frozen on its first colour, device sluggish.
 */
static void console_start_task(void *)
{
    while (!usb_serial_jtag_is_connected()) vTaskDelay(pdMS_TO_TICKS(CONSOLE_HOST_POLL_MS));
    esp_matter::console::init();
    register_console();
    vTaskDelete(NULL);
}

/**
 * Feed a command into the timed position model on the Matter thread, so a
 * physical remote press (RX) or a local `tx` from the web UI keeps the reported
 * position in sync. Argument packs the shade index in the high bits and the
 * Somfy command in the low byte.
 * `invert` decides which physical direction opens; My defers to motion_my's
 * moving-vs-idle branch (stop vs favourite).
 */
static void rx_motion_work(intptr_t arg)
{
    int idx = (int)(arg >> 8);
    uint8_t cmd = (uint8_t)(arg & 0xFF);
    shade_t *s = blind_store_get(idx);
    if (!s || !s->enabled || !s_wc_ep_ids[idx]) return;
    if (cmd == SOMFY_MY) { motion_my(idx); return; }
    bool opening = (cmd == SOMFY_UP) != s->invert;
    motion_go(idx, opening ? 0 : 10000, opening ? s->up_ms : s->down_ms,
              opening ? s->up_lag_ms : s->down_lag_ms, false);
}

/**
 * Receive-frame handler (called from the RX task). Logs every decoded frame —
 * this is the sniffer, and unknown addresses reveal remotes to pair/import. For
 * a shade's own address it advances the rolling-code floor (so our next transmit
 * is not stale-rejected). For it or a linked remote it feeds up/down/My into the
 * timed position model (via rx_motion_work) so the Matter controller reflects a
 * remote used outside it;
 * other commands (PROG and the like) carry no position change and are dropped.
 * Frames within WC_RX_ECHO_GUARD_US of our own transmit are ignored as
 * self-reception.
 */
#define WC_RX_ECHO_GUARD_US (1500 * 1000)
static void app_on_rx_frame(uint32_t addr, uint16_t code, uint8_t cmd)
{
    int idx = -1;
    bool via_link = false;
    for (int i = 0; i < BLIND_MAX_COUNT; i++) {
        if (blind_store_used(i) && blind_store_get(i)->addr == addr) { idx = i; break; }
    }
    if (idx < 0) {
        for (int i = 0; i < BLIND_MAX_COUNT; i++) {
            if (blind_store_used(i) && blind_store_link_addr(i) == addr) { idx = i; via_link = true; break; }
        }
    }
    ESP_LOGI(TAG, "[RX] addr=0x%06lX code=%u cmd=0x%X idx=%d%s",
             (unsigned long)addr, code, cmd, idx, via_link ? " (linked)" : "");
    if (idx < 0) return;  // unknown address — a remote the web discovery step can add
    if (esp_timer_get_time() - s_last_tx_us < WC_RX_ECHO_GUARD_US) return;

    shade_t *s = blind_store_get(idx);
    if (!via_link && code > s->rolling) { s->rolling = code; blind_store_save(); }

    if (!s->enabled || !s_wc_ep_ids[idx]) return;  // not exposed — no endpoint to mirror to
    if (cmd != SOMFY_UP && cmd != SOMFY_DOWN && cmd != SOMFY_MY) return;
    LogErrorOnFailure(chip::DeviceLayer::PlatformMgr().ScheduleWork(rx_motion_work, ((intptr_t)idx << 8) | cmd));
}

/**
 * Bring up storage, RF, the RF worker, and the Matter node (no endpoints yet),
 * start Matter, then restore an endpoint for each exposed shade and start the
 * serial console once a USB host appears; finally log the onboarding codes. RF failure is non-fatal —
 * Matter and config still run.
 */
extern "C" void app_main(void)
{
    blind_store_init();
    diag_boot();

    s_rf_ok = cc1101_init(&s_cc);
    if (s_rf_ok) s_rf_ok = somfy_rts_init(&s_rts, &s_cc);
    if (s_rf_ok) {
        cc1101_set_power(&s_cc, blind_store_tx_power());
        cc1101_set_rxbw(&s_cc, blind_store_rxbw());
    }
    if (!s_rf_ok) ESP_LOGW(TAG, "RF disabled (CC1101 absent?) — Matter/config still run");
    else if (!somfy_rx_init(&s_cc, app_on_rx_frame))
        ESP_LOGW(TAG, "RX disabled — manual-remote sync unavailable, TX still works");

    s_rf_q = xQueueCreate(8, sizeof(rf_job_t));
    xTaskCreate(rf_task, "rf", 4096, NULL, 5, NULL);

    node::config_t node_config;
    s_node = node::create(&node_config, nullptr, nullptr);
    set_product_url();

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    esp_openthread_platform_config_t ot_config = {
        .radio_config = { .radio_mode = RADIO_MODE_NATIVE },
        .host_config  = { .host_connection_mode = HOST_CONNECTION_MODE_NONE },
        .port_config  = { .storage_partition_name = "nvs", .netif_queue_size = 10, .task_queue_size = 10 },
    };
    set_openthread_platform_config(&ot_config);
#endif

    esp_matter::start(nullptr);

    restore_endpoints();
    xTaskCreate(status_led_task, "led", 4096, NULL, 2, NULL);
    xTaskCreate(console_start_task, "con_start", 3072, NULL, 1, NULL);

    s_diag_logs = app_matter_fabric_count() == 0;
    set_diag_logs(s_diag_logs);

    ESP_LOGI(TAG, "Matter QR: %s", app_matter_qr());
    ESP_LOGI(TAG, "Matter manual code: %s", app_matter_manual());
}
