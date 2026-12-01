/*
 * Synchronized LED effects for both halves of the split keyboard.
 *
 * Replaces ZMK's RGB underglow. Modes: solid orange, battery level as a
 * colour, rainbow, breathing orange.
 *
 * Keeping the halves in step:
 *  - The central (left) half owns the state. On every change it sends the
 *    whole state to the peripheral (right) half, together with its own clock.
 *  - Before showing the change itself, the central waits until the peripheral
 *    has actually received it (a tiny GATT read round trip on the split link,
 *    falling back to a timeout). Both halves therefore switch together, even
 *    when the right half's radio is in its low-power listening mode.
 *  - While the LEDs are lit, the central lowers the split link's peripheral
 *    latency so messages reach the right half within one 7.5 ms connection
 *    interval, and re-sends its clock every few seconds. Animations on both
 *    halves are computed from that shared clock, so they stay in phase.
 *    When the LEDs go dark the link goes back to ZMK's power-saving latency.
 *  - Idle auto-off is decided by the central only, so the right half no
 *    longer goes dark on its own while you type with the left hand.
 */

#define DT_DRV_COMPAT zmk_behavior_led_fx

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/util.h>

#include <drivers/behavior.h>
#include <drivers/ext_power.h>
#include <dt-bindings/unicorne/led_fx.h>

#include <zmk/activity.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/workqueue.h>

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
#include <zmk/battery.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

BUILD_ASSERT(DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT),
             "LED FX needs a zmk,behavior-led-fx node (see unicorne.dtsi)");

#define FX_SPLIT_CENTRAL (IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
#define FX_SPLIT_PERIPHERAL                                                                        \
    (IS_ENABLED(CONFIG_ZMK_SPLIT) && !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
#define FX_CENTRAL (!FX_SPLIT_PERIPHERAL)
#define FX_BLE_CENTRAL (FX_SPLIT_CENTRAL && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE))
#define FX_BLE_PERIPHERAL (FX_SPLIT_PERIPHERAL && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE))
#define FX_EXT_POWER IS_ENABLED(CONFIG_ZMK_LED_FX_EXT_POWER)

#if FX_SPLIT_CENTRAL
#include <zmk/split/central.h>
#endif

#if FX_BLE_CENTRAL
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#endif

#if FX_BLE_PERIPHERAL
#include <zmk/events/split_peripheral_status_changed.h>
#endif

/* ---------------------------------------------------------------- tuning */

#define FRAME_MS 20         /* 50 fps while something moves */
#define STATIC_FRAME_MS 250 /* refresh rate for a still picture */
#define FADE_IN_MS 350
#define FADE_OUT_MS 500
#define XFADE_MS 600        /* cross-fade between modes */
#define BRT_RAMP_MS 800     /* time for a full 0 -> 100 % brightness ramp */

#define BREATHE_PERIOD_MS 4000
#define BREATHE_FLOOR 19661 /* dimmest point of a breath, 0.3 perceived */
#define RAINBOW_PERIOD_MS 8000
#define RAINBOW_SPREAD_DEG 0  /* hue step between LEDs; 0 = all LEDs the same colour */
#define BATTERY_LOW_SOC 15    /* below this the battery colour pulses */
#define BATTERY_PULSE_MS 2000

#define SYNC_PERIOD_MS 4000    /* clock re-sync while lit */
#define SYNC_FOLLOWUP_MS 700   /* extra syncs right after a change */
#define SYNC_FOLLOWUPS 2
#define SYNC_TRANSIT_MS 4      /* average central -> peripheral delay */
#define BARRIER_TIMEOUT_MS 400 /* > worst case wake-up of the right half */
#define PEER_SETTLE_MS 1500    /* let the split link finish discovery */

#define FULL 0xFFFFu
#define HUE_FULL (6u << 16)
#define HUE_DEG(d) ((uint32_t)(d) * HUE_FULL / 360u)

#define STRIP_NODE DT_CHOSEN(zmk_underglow)
#define NUM_PIXELS DT_PROP(STRIP_NODE, chain_length)
#define BEHAVIOR_NAME DEVICE_DT_NAME(DT_DRV_INST(0))

/* Internal commands, posted to the same inbox as keymap commands. */
#define INT_AWAKE 0x70
#define INT_IDLE 0x71
#define INT_PEER_LOST 0x72
#define INT_PEER_FOUND 0x73

enum fx_mode {
    FX_MODE_SOLID,
    FX_MODE_BATTERY,
    FX_MODE_RAINBOW,
    FX_MODE_BREATHE,
    FX_MODE_COUNT,
};

struct fx_state {
    bool on;    /* user switch */
    bool awake; /* keyboard not idle */
    uint8_t mode;
    uint8_t brt; /* percent */
};

struct rgb16 {
    uint32_t r, g, b; /* 0..FULL */
};

static inline bool fx_lit(const struct fx_state *s) { return s->on && s->awake; }

static inline bool fx_same(const struct fx_state *a, const struct fx_state *b) {
    return a->on == b->on && a->awake == b->awake && a->mode == b->mode && a->brt == b->brt;
}

#if FX_SPLIT_CENTRAL
static uint32_t fx_encode(const struct fx_state *s) {
    return LFX_SYNC | (s->on ? BIT(8) : 0) | (s->awake ? BIT(9) : 0) |
           ((uint32_t)(s->mode & 0xF) << 12) | ((uint32_t)s->brt << 16);
}
#endif

#if FX_SPLIT_PERIPHERAL
static struct fx_state fx_decode(uint32_t p) {
    return (struct fx_state){
        .on = p & BIT(8),
        .awake = p & BIT(9),
        .mode = (p >> 12) & 0xF,
        .brt = (p >> 16) & 0xFF,
    };
}
#endif

#define FX_WQ zmk_workqueue_lowprio_work_q()

/* Queue a command for the LED work queue (any thread). */
static void fx_post(uint32_t p1, uint32_t p2);

/* ------------------------------------------------------------- rendering */

/* Everything below is only touched from the low priority work queue. */

static const struct device *const strip = DEVICE_DT_GET(STRIP_NODE);
#if FX_EXT_POWER
static const struct device *const ext_power = DEVICE_DT_GET(DT_INST(0, zmk_ext_power_generic));
#endif

static struct led_rgb pixels[NUM_PIXELS];

static struct fx_state shown = {.mode = FX_MODE_SOLID, .brt = CONFIG_ZMK_LED_FX_BRT_START};
static uint8_t prev_mode;
static uint32_t level;        /* master fade, 0..FULL */
static uint32_t xfade = FULL; /* progress of the mode cross-fade */
static uint32_t brt_cur;      /* brightness, percent << 8 */
static uint32_t last_frame_ms;
static bool running;

/* Animation clock = local uptime + offset (offset is 0 on the central). */
static int32_t clk_offset;
static int32_t clk_target;
#if FX_SPLIT_PERIPHERAL
static bool clk_valid;
#endif

static void set_power(bool on) {
#if FX_EXT_POWER
    if (!device_is_ready(ext_power)) {
        return;
    }
    int cur = ext_power_get(ext_power);
    if (on && cur <= 0) {
        ext_power_enable(ext_power);
    } else if (!on && cur > 0) {
        ext_power_disable(ext_power);
    }
#endif
}

static uint32_t approach(uint32_t cur, uint32_t target, uint32_t step) {
    step = MAX(step, 1);
    if (cur < target) {
        return MIN(cur + step, target);
    }
    return cur > target + step ? cur - step : target;
}

/* Fully saturated hue (0..HUE_FULL) to 16 bit RGB. */
static struct rgb16 hue_rgb(uint32_t hue) {
    uint32_t f = hue & 0xFFFF;
    uint32_t up = f, down = FULL - f;

    switch ((hue % HUE_FULL) >> 16) {
    case 0:
        return (struct rgb16){FULL, up, 0};
    case 1:
        return (struct rgb16){down, FULL, 0};
    case 2:
        return (struct rgb16){0, FULL, up};
    case 3:
        return (struct rgb16){0, down, FULL};
    case 4:
        return (struct rgb16){up, 0, FULL};
    default:
        return (struct rgb16){FULL, 0, down};
    }
}

/* a -> b as k goes 0 -> FULL */
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t k) {
    return (uint32_t)(((uint64_t)a * (FULL - k) + (uint64_t)b * k) / FULL);
}

static struct rgb16 dim(struct rgb16 c, uint32_t k) {
    return (struct rgb16){c.r * k / FULL, c.g * k / FULL, c.b * k / FULL};
}

/* Smooth 0..FULL..0 wave, returned as linear light (perceived^2). */
static uint32_t breath(uint32_t t, uint32_t period) {
    uint32_t ph = (uint32_t)(((uint64_t)(t % period) << 17) / period); /* 0..2*FULL */
    uint32_t x = ph <= FULL ? ph : (2 * FULL + 1) - ph;                /* triangle */
    uint64_t xx = ((uint64_t)x * x) >> 16;
    uint32_t s = MIN((uint32_t)((xx * (3u * 0x10000 - 2u * x)) >> 16), FULL); /* smoothstep */
    uint32_t p = BREATHE_FLOOR + (uint32_t)(((uint64_t)(FULL - BREATHE_FLOOR) * s) >> 16);
    return (p * p) >> 16;
}

static uint8_t battery_soc(void) {
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    return zmk_battery_state_of_charge();
#else
    return 100;
#endif
}

static struct rgb16 orange(void) { return hue_rgb(HUE_DEG(CONFIG_ZMK_LED_FX_HUE)); }

/* Colour of pixel `idx` (counted across both halves) at animation time t. */
static struct rgb16 mode_color(uint8_t mode, uint32_t t, uint32_t idx) {
    switch (mode) {
    case FX_MODE_BATTERY: {
        /* red at 10 % and below, through orange and yellow, green at 90 %+ */
        uint32_t soc = CLAMP(battery_soc(), 10, 90);
        struct rgb16 c = hue_rgb((soc - 10) * HUE_DEG(120) / 80);
        return soc <= BATTERY_LOW_SOC ? dim(c, breath(t, BATTERY_PULSE_MS)) : c;
    }
    case FX_MODE_RAINBOW: {
        uint32_t base = (uint32_t)(((uint64_t)(t % RAINBOW_PERIOD_MS) * HUE_FULL) /
                                   RAINBOW_PERIOD_MS);
        return hue_rgb((base + idx * HUE_DEG(RAINBOW_SPREAD_DEG)) % HUE_FULL);
    }
    case FX_MODE_BREATHE:
        return dim(orange(), breath(t, BREATHE_PERIOD_MS));
    case FX_MODE_SOLID:
    default:
        return orange();
    }
}

static bool mode_animated(uint8_t mode) {
    return mode == FX_MODE_RAINBOW || mode == FX_MODE_BREATHE ||
           (mode == FX_MODE_BATTERY && battery_soc() <= BATTERY_LOW_SOC);
}

static inline uint8_t to8(uint32_t c, uint32_t scale) {
    return (uint8_t)(((uint64_t)c * scale * 255u + ((uint64_t)FULL * FULL / 2)) /
                     ((uint64_t)FULL * FULL));
}

static void frame_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(frame_work, frame_work_cb);

static void frame_work_cb(struct k_work *work) {
    uint32_t now = k_uptime_get_32();
    uint32_t dt = MIN(now - last_frame_ms, 100);
    last_frame_ms = now;

    bool lit = fx_lit(&shown);
    uint32_t level_target = lit ? FULL : 0;
    uint32_t brt_target = (uint32_t)shown.brt << 8;

    level = approach(level, level_target, dt * FULL / (lit ? FADE_IN_MS : FADE_OUT_MS));
    xfade = approach(xfade, FULL, dt * FULL / XFADE_MS);
    brt_cur = approach(brt_cur, brt_target, dt * (100u << 8) / BRT_RAMP_MS);

    /* Ease the animation clock onto the central's instead of jumping. */
    if (clk_offset != clk_target) {
        int32_t diff = clk_target - clk_offset;
        int32_t step = MAX(1, (int32_t)dt / 10);
        clk_offset = abs(diff) > 2000 ? clk_target : clk_offset + CLAMP(diff, -step, step);
    }

    uint32_t t = now + (uint32_t)clk_offset;
    uint32_t fade = (level * level) >> 16;             /* perceived -> linear */
    uint32_t scale = fade * brt_cur / (100u << 8);     /* 0..FULL */
    uint32_t base_idx = FX_SPLIT_PERIPHERAL ? NUM_PIXELS : 0;

    for (int i = 0; i < NUM_PIXELS; i++) {
        struct rgb16 c = mode_color(shown.mode, t, base_idx + i);
        if (xfade < FULL) {
            struct rgb16 o = mode_color(prev_mode, t, base_idx + i);
            c = (struct rgb16){mix(o.r, c.r, xfade), mix(o.g, c.g, xfade), mix(o.b, c.b, xfade)};
        }
        pixels[i] = (struct led_rgb){.r = to8(c.r, scale), .g = to8(c.g, scale), .b = to8(c.b, scale)};
    }

    int err = led_strip_update_rgb(strip, pixels, NUM_PIXELS);
    if (err < 0) {
        LOG_ERR("LED strip update failed: %d", err);
    }

    if (!lit && level == 0) {
        running = false;
        set_power(false);
        return;
    }

    bool moving = level != level_target || xfade < FULL || brt_cur != brt_target ||
                  clk_offset != clk_target || mode_animated(shown.mode) ||
                  (xfade < FULL && mode_animated(prev_mode));
    k_work_reschedule_for_queue(FX_WQ, &frame_work, K_MSEC(moving ? FRAME_MS : STATIC_FRAME_MS));
}

static void apply_state(struct fx_state st) {
    if (st.mode >= FX_MODE_COUNT) {
        st.mode = FX_MODE_SOLID;
    }
    st.brt = CLAMP(st.brt, CONFIG_ZMK_LED_FX_BRT_STEP, 100);

    if (level == 0) {
        /* Dark: no cross-fade or brightness ramp, the fade-in covers it. */
        xfade = FULL;
        brt_cur = (uint32_t)st.brt << 8;
    } else if (st.mode != shown.mode) {
        prev_mode = shown.mode;
        xfade = 0;
    }

    shown = st;

    if (fx_lit(&shown)) {
        set_power(true);
    }
    if (!running) {
        running = true;
        last_frame_ms = k_uptime_get_32();
    }
    k_work_reschedule_for_queue(FX_WQ, &frame_work, K_NO_WAIT);
}

/* ------------------------------------------------- central: state owner */

#if FX_CENTRAL

struct fx_saved {
    bool on;
    uint8_t mode;
    uint8_t brt;
};

static struct fx_saved user = {
    .on = true,
    .mode = FX_MODE_SOLID,
    .brt = CONFIG_ZMK_LED_FX_BRT_START,
};
static bool awake = true;
static bool booted;

static struct fx_state wanted(void) {
    return (struct fx_state){.on = user.on, .awake = awake, .mode = user.mode, .brt = user.brt};
}

#if IS_ENABLED(CONFIG_SETTINGS)
static void save_work_cb(struct k_work *work) {
    int err = settings_save_one("led_fx/state", &user, sizeof(user));
    if (err) {
        LOG_ERR("Failed to save LED state: %d", err);
    }
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_work_cb);
#endif

static void schedule_save(void) {
#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_reschedule_for_queue(FX_WQ, &save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
#endif
}

#if FX_BLE_CENTRAL

/* The split link is the one connection where this half is the BLE central. */
static void find_split_conn(struct bt_conn *conn, void *data) {
    struct bt_conn **out = data;
    struct bt_conn_info info;

    if (*out == NULL && bt_conn_get_info(conn, &info) == 0 &&
        info.role == BT_CONN_ROLE_CENTRAL && info.state == BT_CONN_STATE_CONNECTED) {
        *out = bt_conn_ref(conn);
    }
}

static struct bt_conn *split_conn_get(void) {
    struct bt_conn *conn = NULL;
    bt_conn_foreach(BT_CONN_TYPE_LE, find_split_conn, &conn);
    return conn;
}

static bool peer_connected(void) {
    struct bt_conn *conn = split_conn_get();
    if (conn) {
        bt_conn_unref(conn);
    }
    return conn != NULL;
}

/* -1 unknown, 0 ZMK's power-saving latency, 1 low latency. */
static int latency_low = -1;

static void set_latency(bool low) {
    if (latency_low == (int)low) {
        return;
    }
    struct bt_conn *conn = split_conn_get();
    if (!conn) {
        return;
    }
    struct bt_le_conn_param param = BT_LE_CONN_PARAM_INIT(
        CONFIG_ZMK_SPLIT_BLE_PREF_INT, CONFIG_ZMK_SPLIT_BLE_PREF_INT,
        low ? CONFIG_ZMK_LED_FX_LIT_LATENCY : CONFIG_ZMK_SPLIT_BLE_PREF_LATENCY,
        CONFIG_ZMK_SPLIT_BLE_PREF_TIMEOUT);
    int err = bt_conn_le_param_update(conn, &param);
    bt_conn_unref(conn);
    if (err == 0 || err == -EALREADY) {
        latency_low = low;
    } else {
        LOG_WRN("Split latency update failed: %d", err);
    }
}

/*
 * Barrier: after the state has been queued for the peripheral, read a tiny
 * attribute from it. The response can only come back once the peripheral
 * has woken up and received everything queued before the read, so that is
 * the moment the central shows the same state.
 */
extern struct k_work_q split_central_split_run_q; /* ZMK's split command queue */

static struct bt_gatt_read_params read_params;
static bool read_busy;
static uint32_t read_gen;
static uint32_t barrier_gen;
static bool barrier_waiting;
static struct fx_state barrier_state;

static void barrier_done_cb(struct k_work *work);
static K_WORK_DEFINE(barrier_done_work, barrier_done_cb);

static uint8_t barrier_read_cb(struct bt_conn *conn, uint8_t err,
                               struct bt_gatt_read_params *params, const void *data,
                               uint16_t length) {
    k_work_submit_to_queue(FX_WQ, &barrier_done_work);
    return BT_GATT_ITER_STOP;
}

/* Runs on ZMK's split queue, so the read goes out after the state write. */
static void barrier_read_cb_work(struct k_work *work) {
    int err = -ENOTCONN;
    struct bt_conn *conn = split_conn_get();

    if (conn) {
        read_params = (struct bt_gatt_read_params){
            .func = barrier_read_cb,
            .handle_count = 0,
            .by_uuid = {.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
                        .end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
                        .uuid = BT_UUID_GAP_DEVICE_NAME},
        };
        err = bt_gatt_read(conn, &read_params);
        bt_conn_unref(conn);
    }
    if (err) {
        LOG_DBG("Barrier read not sent: %d", err);
        k_work_submit_to_queue(FX_WQ, &barrier_done_work);
    }
}
static K_WORK_DEFINE(barrier_read_work, barrier_read_cb_work);

static void barrier_kick(void) {
    read_busy = true;
    read_gen = barrier_gen;
    k_work_submit_to_queue(&split_central_split_run_q, &barrier_read_work);
}

static void barrier_timeout_cb(struct k_work *work) {
    if (barrier_waiting) {
        LOG_DBG("Barrier timed out");
        barrier_waiting = false;
        apply_state(barrier_state);
    }
}
static K_WORK_DELAYABLE_DEFINE(barrier_timeout_work, barrier_timeout_cb);

static void barrier_done_cb(struct k_work *work) {
    read_busy = false;
    if (!barrier_waiting) {
        return;
    }
    if (read_gen == barrier_gen) {
        barrier_waiting = false;
        k_work_cancel_delayable(&barrier_timeout_work);
        apply_state(barrier_state);
    } else {
        barrier_kick(); /* a newer state went out after this read */
    }
}

static void barrier_start(struct fx_state st) {
    barrier_gen++;
    barrier_state = st;
    if (!barrier_waiting) {
        barrier_waiting = true;
        k_work_schedule_for_queue(FX_WQ, &barrier_timeout_work, K_MSEC(BARRIER_TIMEOUT_MS));
    }
    if (!read_busy) {
        barrier_kick();
    }
}

static int sync_followups;

static void sync_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(sync_work, sync_work_cb);

static void send_sync(const struct fx_state *st) {
    struct zmk_behavior_binding binding = {
        .behavior_dev = BEHAVIOR_NAME,
        .param1 = fx_encode(st),
        .param2 = k_uptime_get_32() + SYNC_TRANSIT_MS,
    };
    struct zmk_behavior_binding_event event = {.timestamp = k_uptime_get()};

    for (int i = 0; i < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; i++) {
        zmk_split_central_invoke_behavior(i, &binding, event, true);
    }
}

static void sync_work_cb(struct k_work *work) {
    struct fx_state st = wanted();
    if (!booted || !fx_lit(&st) || !peer_connected()) {
        return;
    }
    set_latency(true);
    send_sync(&st);

    uint32_t next = SYNC_PERIOD_MS;
    if (sync_followups > 0) {
        sync_followups--;
        next = SYNC_FOLLOWUP_MS;
    }
    k_work_reschedule_for_queue(FX_WQ, &sync_work, K_MSEC(next));
}

static void conn_connected(struct bt_conn *conn, uint8_t err) {
    struct bt_conn_info info;
    if (!err && bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_CENTRAL) {
        fx_post(INT_PEER_FOUND, 0);
    }
}

BT_CONN_CB_DEFINE(led_fx_conn_cbs) = {
    .connected = conn_connected,
};

#endif /* FX_BLE_CENTRAL */

static void publish(void) {
    struct fx_state st = wanted();

#if FX_BLE_CENTRAL
    bool lit = fx_lit(&st);

    if (!peer_connected()) {
        /* Nobody to wait for; drop any barrier still pending for the peer. */
        barrier_waiting = false;
        k_work_cancel_delayable(&barrier_timeout_work);
        k_work_cancel_delayable(&sync_work);
        apply_state(st);
        return;
    }
    if (lit) {
        set_latency(true); /* takes effect a few intervals later */
    }
    send_sync(&st);
    barrier_start(st);
    if (lit) {
        sync_followups = SYNC_FOLLOWUPS;
        k_work_reschedule_for_queue(FX_WQ, &sync_work, K_MSEC(SYNC_FOLLOWUP_MS));
    } else {
        k_work_cancel_delayable(&sync_work);
        set_latency(false);
    }
#elif FX_SPLIT_CENTRAL
    struct zmk_behavior_binding binding = {
        .behavior_dev = BEHAVIOR_NAME,
        .param1 = fx_encode(&st),
        .param2 = k_uptime_get_32(),
    };
    struct zmk_behavior_binding_event event = {.timestamp = k_uptime_get()};
    for (int i = 0; i < ZMK_SPLIT_CENTRAL_PERIPHERAL_COUNT; i++) {
        zmk_split_central_invoke_behavior(i, &binding, event, true);
    }
    apply_state(st);
#else
    apply_state(st);
#endif
}

static void handle_msg(uint32_t p1, uint32_t p2, uint32_t rx_ms) {
    struct fx_saved before = user;

    switch (p1 & 0xFF) {
    case LFX_TOG:
        user.on = !user.on;
        break;
    case LFX_ON:
        user.on = true;
        break;
    case LFX_OFF:
        user.on = false;
        break;
    case LFX_BRI:
        user.brt = MIN(100, user.brt + CONFIG_ZMK_LED_FX_BRT_STEP);
        break;
    case LFX_BRD:
        user.brt = MAX(CONFIG_ZMK_LED_FX_BRT_STEP, (int)user.brt - CONFIG_ZMK_LED_FX_BRT_STEP);
        break;
    case LFX_NEXT:
        user.mode = (user.mode + 1) % FX_MODE_COUNT;
        break;
    case LFX_PREV:
        user.mode = (user.mode + FX_MODE_COUNT - 1) % FX_MODE_COUNT;
        break;
    case INT_AWAKE:
    case INT_IDLE: {
        bool now_awake = (p1 & 0xFF) == INT_AWAKE;
        if (now_awake == awake) {
            return;
        }
        awake = now_awake;
        if (!user.on) {
            return; /* nothing visible changes */
        }
        break;
    }
#if FX_BLE_CENTRAL
    case INT_PEER_FOUND: {
        latency_low = 0;   /* ZMK connects with its own latency */
        read_busy = false; /* a read on the old link died with it */
        struct fx_state st = wanted();
        if (booted && fx_lit(&st)) {
            sync_followups = SYNC_FOLLOWUPS;
            k_work_reschedule_for_queue(FX_WQ, &sync_work, K_MSEC(PEER_SETTLE_MS));
        }
        return;
    }
#endif
    default:
        return;
    }

    if (!booted) {
        return;
    }
    if (memcmp(&before, &user, sizeof(user)) != 0) {
        schedule_save();
    }
    publish();
}

static void boot_work_cb(struct k_work *work) {
    if (booted) {
        return;
    }
    booted = true;
    if (user.mode >= FX_MODE_COUNT) {
        user.mode = FX_MODE_SOLID;
    }
    user.brt = CLAMP(user.brt, CONFIG_ZMK_LED_FX_BRT_STEP, 100);
#if IS_ENABLED(CONFIG_ZMK_LED_FX_AUTO_OFF_IDLE)
    awake = zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE;
#endif
    publish();
}
static K_WORK_DELAYABLE_DEFINE(boot_work, boot_work_cb);

#if IS_ENABLED(CONFIG_SETTINGS)
static int fx_settings_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg) {
    const char *next;

    if (settings_name_steq(name, "state", &next) && !next) {
        if (len != sizeof(user)) {
            return -EINVAL;
        }
        int rc = read_cb(cb_arg, &user, sizeof(user));
        return MIN(rc, 0);
    }
    return -ENOENT;
}

static int fx_settings_commit(void) {
    k_work_reschedule_for_queue(FX_WQ, &boot_work, K_NO_WAIT);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(led_fx, "led_fx", NULL, fx_settings_set, fx_settings_commit, NULL);
#endif

#if IS_ENABLED(CONFIG_ZMK_LED_FX_AUTO_OFF_IDLE)
static int fx_activity_listener(const zmk_event_t *eh) {
    fx_post(zmk_activity_get_state() == ZMK_ACTIVITY_ACTIVE ? INT_AWAKE : INT_IDLE, 0);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_fx, fx_activity_listener);
ZMK_SUBSCRIPTION(led_fx, zmk_activity_state_changed);
#endif

#endif /* FX_CENTRAL */

/* ------------------------------------------- peripheral: follow central */

#if FX_SPLIT_PERIPHERAL

static void handle_msg(uint32_t p1, uint32_t p2, uint32_t rx_ms) {
    switch (p1 & 0xFF) {
    case LFX_SYNC: {
        struct fx_state st = fx_decode(p1);
        clk_target = (int32_t)(p2 - rx_ms);
        if (!clk_valid) {
            clk_offset = clk_target;
            clk_valid = true;
        }
        if (!fx_same(&st, &shown)) {
            apply_state(st);
        } else if (running && clk_offset != clk_target) {
            k_work_reschedule_for_queue(FX_WQ, &frame_work, K_NO_WAIT);
        }
        break;
    }
    case INT_PEER_LOST: {
        /* Central gone (asleep or out of range): go dark, re-sync later. */
        struct fx_state st = shown;
        st.on = false;
        clk_valid = false;
        apply_state(st);
        break;
    }
    default:
        break;
    }
}

#if FX_BLE_PERIPHERAL
static int fx_split_listener(const zmk_event_t *eh) {
    const struct zmk_split_peripheral_status_changed *ev =
        as_zmk_split_peripheral_status_changed(eh);
    if (ev && !ev->connected) {
        fx_post(INT_PEER_LOST, 0);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_fx, fx_split_listener);
ZMK_SUBSCRIPTION(led_fx, zmk_split_peripheral_status_changed);
#endif

#endif /* FX_SPLIT_PERIPHERAL */

/* ---------------------------------------------------------------- inbox */

struct fx_msg {
    uint32_t p1;
    uint32_t p2;
    uint32_t rx_ms;
};

K_MSGQ_DEFINE(fx_msgq, sizeof(struct fx_msg), 8, 4);

static void msg_work_cb(struct k_work *work) {
    struct fx_msg msg;
    while (k_msgq_get(&fx_msgq, &msg, K_NO_WAIT) == 0) {
        handle_msg(msg.p1, msg.p2, msg.rx_ms);
    }
}
static K_WORK_DEFINE(msg_work, msg_work_cb);

static void fx_post(uint32_t p1, uint32_t p2) {
    struct fx_msg msg = {.p1 = p1, .p2 = p2, .rx_ms = k_uptime_get_32()};
    if (k_msgq_put(&fx_msgq, &msg, K_NO_WAIT) != 0) {
        LOG_WRN("LED FX inbox full");
    }
    k_work_submit_to_queue(FX_WQ, &msg_work);
}

/* VCC may have been restored to "on" from settings; switch it off if dark. */
static void power_check_cb(struct k_work *work) {
    if (!running && !fx_lit(&shown)) {
        set_power(false);
    }
}
static K_WORK_DELAYABLE_DEFINE(power_check_work, power_check_cb);

static int led_fx_init(void) {
    if (!device_is_ready(strip)) {
        LOG_ERR("LED strip not ready");
        return -ENODEV;
    }
    k_work_schedule_for_queue(FX_WQ, &power_check_work, K_SECONDS(3));
#if FX_CENTRAL
    /* Normally started from the settings commit; this is the fallback. */
    k_work_schedule_for_queue(FX_WQ, &boot_work, K_SECONDS(2));
#endif
    return 0;
}

SYS_INIT(led_fx_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

/* ------------------------------------------------------------- behavior */

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
static const struct behavior_parameter_value_metadata param_values[] = {
    {.display_name = "Toggle On/Off", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = LFX_TOG},
    {.display_name = "Turn On", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = LFX_ON},
    {.display_name = "Turn Off", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = LFX_OFF},
    {.display_name = "Brightness Up", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = LFX_BRI},
    {.display_name = "Brightness Down", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = LFX_BRD},
    {.display_name = "Next Mode", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = LFX_NEXT},
    {.display_name = "Previous Mode", .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = LFX_PREV},
};

static const struct behavior_parameter_metadata_set param_sets[] = {{
    .param1_values = param_values,
    .param1_values_len = ARRAY_SIZE(param_values),
}};

static const struct behavior_parameter_metadata metadata = {
    .sets_len = ARRAY_SIZE(param_sets),
    .sets = param_sets,
};
#endif

static int on_binding_pressed(struct zmk_behavior_binding *binding,
                              struct zmk_behavior_binding_event event) {
    fx_post(binding->param1, binding->param2);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_binding_released(struct zmk_behavior_binding *binding,
                               struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

/*
 * Central locality: keymap presses are handled on the left half only. The
 * left half then drives the right half itself with LFX_SYNC messages.
 */
static const struct behavior_driver_api led_fx_driver_api = {
    .binding_pressed = on_binding_pressed,
    .binding_released = on_binding_released,
    .locality = BEHAVIOR_LOCALITY_CENTRAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
                        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &led_fx_driver_api);
