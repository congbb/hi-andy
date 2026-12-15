#ifndef _BATTERY_H_
#define _BATTERY_H_

// Optional battery gauge. This board's schematic decides whether it can be measured at all: it needs a
// battery connected through a resistor divider to an ADC pin. Until BATTERY_ADC_GPIO is defined in
// config.h, Percent() returns -1 and the screen simply leaves the battery out.
#include "config.h"

#ifdef BATTERY_ADC_GPIO
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_timer.h>

#include <algorithm>
#include <cmath>

#include "settings.h"

#ifndef BATTERY_DIVIDER
#define BATTERY_DIVIDER 2.0f   // battery voltage = pin voltage x this
#endif

class Battery {
    struct St { bool charging = false; float prev = 0; float smooth = 0; bool have = false; float top = 0; };
    static St& State() { static St st; return st; }

    // Divider/ADC error differs per board (one board read 4.14 V where the charger holds the cell at
    // 4.20 V, so a full cell showed ~80 % after a reboot). The factor is learned during charging (see
    // Display) and kept in NVS ("battery"/"vcal", x10000).
    static float& Cal() {
        static float cal = [] {
            Settings s("battery", false);
            int32_t v = s.GetInt("vcal", 10000);
            return (v >= 9500 && v <= 10600) ? v / 10000.0f : 1.0f;
        }();
        return cal;
    }
    // The charger's CV phase holds the cell at 4.20 V (TP4054): measured is what the gauge reads there.
    static void LearnCv(float measured) {
        float cal = Cal();
        float next = std::clamp(cal * 4.20f / measured, 0.95f, 1.06f);
        if (std::fabs(next - cal) < 0.003f) return;
        float k = next / cal;                      // rescale state so the change is not taken as a jump
        St& st = State();
        st.prev *= k; st.smooth *= k; st.top *= k;
        Cal() = next;
        Settings s("battery", true);
        s.SetInt("vcal", static_cast<int32_t>(std::lround(next * 10000)));
    }
public:
    // The board has no pin that tells us the charger is on (TP4054 CHRG is not wired to a GPIO), so
    // "charging" is guessed from the voltage: it jumps up when USB is plugged in and drops when pulled.
    static bool Charging() { return State().charging; }

    // 0..100, or -1 when there is no reading.
    static int Percent() {
        static adc_oneshot_unit_handle_t unit = nullptr;
        static adc_cali_handle_t cali = nullptr;
        static adc_channel_t channel;
        static bool tried = false, ok = false;
        static int64_t last_us = 0;
        static int last_pct = -1;
        int64_t now = esp_timer_get_time();
        if (tried && ok && now - last_us < 5000000) return last_pct;
        if (!tried) {
            tried = true;
            adc_unit_t unit_id;
            if (adc_oneshot_io_to_channel(BATTERY_ADC_GPIO, &unit_id, &channel) != ESP_OK) return -1;
            adc_oneshot_unit_init_cfg_t init = {};
            init.unit_id = unit_id;
            if (adc_oneshot_new_unit(&init, &unit) != ESP_OK) return -1;
            adc_oneshot_chan_cfg_t cfg = {};
            cfg.atten = ADC_ATTEN_DB_12;
            cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
            if (adc_oneshot_config_channel(unit, channel, &cfg) != ESP_OK) return -1;
            adc_cali_curve_fitting_config_t cc = {};
            cc.unit_id = unit_id;
            cc.chan = channel;
            cc.atten = ADC_ATTEN_DB_12;
            cc.bitwidth = ADC_BITWIDTH_DEFAULT;
            if (adc_cali_create_scheme_curve_fitting(&cc, &cali) != ESP_OK) cali = nullptr;
            ok = true;
        }
        if (!ok) return -1;
        long sum = 0;
        for (int i = 0; i < 8; ++i) {
            int raw = 0;
            adc_oneshot_read(unit, channel, &raw);
            sum += raw;
        }
        int raw = static_cast<int>(sum / 8);
        int mv = 0;
        if (cali) {
            adc_cali_raw_to_voltage(cali, raw, &mv);
        } else {
            mv = raw * 3100 / 4095;
        }
        float volts = mv * BATTERY_DIVIDER / 1000.0f * Cal();
        St& st = State();
        if (!st.have) {
            st.have = true;
            st.prev = st.smooth = volts;
        } else {
            float jump = volts - st.prev;           // sampled every ~5 s
            if (jump >= 0.07f) {                    // USB plugged in
                st.charging = true;
                st.smooth = volts;
                st.top = volts;
            } else if (jump <= -0.07f) {            // USB pulled out (or a heavy load started)
                st.charging = false;
                st.smooth = volts;
            } else {
                st.smooth = st.smooth * 0.7f + volts * 0.3f;
            }
            st.prev = volts;
        }
        if (st.smooth >= 4.22f) st.charging = true;  // above what a resting cell can show
        // Pulling the cable out near full gives almost no drop (the charge current is already tiny), so the
        // -0.07 V jump above never comes and the bolt stayed on. On the charger the voltage only rises or
        // holds; if it sinks below the highest point of this charge, the cell is feeding the board. Near the
        // top the charger holds the voltage dead flat, so a smaller drop is enough there.
        if (st.charging) {
            st.top = std::max(st.top, st.smooth);
            if (st.smooth < st.top - (st.top >= 4.12f ? 0.03f : 0.05f)) st.charging = false;
        }
        volts = st.smooth;
        // While charging the cell voltage is pushed up by the charger; take that off.
        // Measured: 65% -> 58% and 85% -> 75% when unplugged, so the lift is about 0.19 V and stays that
        // way until nearly full. Only fade it out between 4.15 V and 4.22 V (end of charge).
        if (st.charging) {
            float lift = 0.19f;
            if (volts > 4.15f) lift = volts >= 4.22f ? 0.05f : 0.19f - (volts - 4.15f) * 2.0f;
            volts -= lift;
        }
        // Single lithium cell, voltage to percent. The board itself loads the cell, so a full one reads about
        // 4.15 V once the charger is off, not 4.20 V.
        static const float v[] = {3.30f, 3.50f, 3.60f, 3.70f, 3.80f, 3.90f, 4.00f, 4.10f, 4.15f};
        static const int p[] = {0, 5, 12, 25, 45, 62, 78, 93, 100};
        int pct = 100;
        if (volts <= v[0]) {
            pct = 0;
        } else if (volts < v[8]) {
            for (int i = 1; i < 9; ++i) {
                if (volts <= v[i]) {
                    pct = p[i - 1] + static_cast<int>((volts - v[i - 1]) / (v[i] - v[i - 1]) * (p[i] - p[i - 1]));
                    break;
                }
            }
        }
        last_us = now;
        last_pct = pct;
        return pct;
    }

    // The percent shown on screen, made to look calm: the voltage-only gauge is only an estimate (it sags
    // whenever the speaker or Wi-Fi draws current, and plugging the charger in lifts it), so
    //  - readings taken while sound is playing are skipped (up to 15 min, then used anyway),
    //  - the number moves in 5 % steps, one step at a time, and only after the reading has stayed past
    //    the next step for a while (1 min going down, 2 min going up),
    //  - unplugged it only goes down, on the charger it only goes up,
    //  - plugging in or pulling out the charger keeps the number as it is (3 min hold).
    //  - on the charger, once the voltage has levelled off near full (CV phase), it climbs on time alone.
    // The number is kept in NVS ("battery"/"shown") so a reboot carries on from it (see Calm).
    // -1 = no reading.
    static int Display(bool busy) {
        static int saved = LoadShown();
        const int shown = Calm(busy);
        if (shown >= 0 && shown != saved) {       // 5 % steps, so only a few writes per charge cycle
            saved = shown;
            Settings s("battery", true);
            s.SetInt("shown", shown);
        }
        return shown;
    }

private:
    static int LoadShown() {
        Settings s("battery", false);
        int v = s.GetInt("shown", -1);
        return (v >= 0 && v <= 100) ? v : -1;
    }

    static int Calm(bool busy) {
        struct D { int shown = -1; int dir = 0; int64_t since = 0; int64_t busy_since = 0; int64_t hold_until = 0; bool chg = false;
                  float cv_top = 0; int64_t cv_since = 0; int64_t cv_step = 0; bool cv_learned = false; };
        static D d;
        const int64_t now = esp_timer_get_time();
        if (busy) {
            if (!d.busy_since) d.busy_since = now;
            if (d.shown >= 0 && now - d.busy_since < 15LL * 60 * 1000000) return d.shown;
        } else {
            d.busy_since = 0;
        }
        const int pct = Percent();
        if (pct < 0) return d.shown;
        const bool chg = Charging();
        if (d.shown < 0) {
            d.shown = std::min(100, (pct + 2) / 5 * 5);
            d.chg = chg;
            // Starting up (Wi-Fi, screen) pulls the voltage down, so the first reading is low: a full cell
            // came back as 90 %. Keep the number from before power-off unless the reading is clearly
            // different (charged, drained or swapped while off), and let the voltage settle first.
            const int before = LoadShown();
            if (before >= 0 && pct >= before - 15 && pct < before + 10) {
                d.shown = before;
                d.hold_until = now + 3LL * 60 * 1000000;
            }
            return d.shown;
        }
        if (chg != d.chg) {                       // charger plugged in or pulled out: keep the number
            d.chg = chg;
            d.hold_until = now + 3LL * 60 * 1000000;
            d.dir = 0;
        }
        if (now < d.hold_until) return d.shown;
        int dir = 0;
        if (!chg && pct <= d.shown - 5) dir = -1;
        else if (chg && pct >= d.shown + 5 && d.shown < 100) dir = 1;
        // The charger guess can miss a plug-in: a reading far above the number still lets it climb (slowly).
        else if (!chg && pct >= d.shown + 20) dir = 1;
        // Near the end of a charge the charger holds the cell at a fixed voltage (CV phase): the cell keeps
        // filling but the voltage barely moves, so the voltage gauge stalls around 70-80 % (seen on a real
        // board: stuck at 70 % for hours, 80 % after unplugging). Once the charging voltage is high and has
        // stopped rising for 10 min, climb 5 % every 8 min on time alone, up to 100.
        if (chg) {
            const float v = State().smooth;
            if (!d.cv_top || v > d.cv_top + 0.015f) {
                d.cv_top = v;
                d.cv_since = now;
                d.cv_step = 0;
            }
            const bool plateau = d.cv_top >= 4.05f && now - d.cv_since >= 10LL * 60 * 1000000;
            if (plateau && !d.cv_learned) {
                d.cv_learned = true;
                if (d.cv_top >= 4.10f) LearnCv(State().smooth);   // a weak USB supply can stall lower
                d.cv_top = State().smooth;
            }
            if (plateau && d.shown < 100 && dir <= 0) {
                if (!d.cv_step) d.cv_step = now;
                if (now - d.cv_step >= 8LL * 60 * 1000000) {
                    d.shown = std::min(100, d.shown + 5);
                    d.cv_step = now;
                }
                d.dir = 0;
                return d.shown;
            }
        } else {
            d.cv_top = 0;
            d.cv_learned = false;
        }
        if (dir == 0) {
            d.dir = 0;
            return d.shown;
        }
        if (dir != d.dir) {
            d.dir = dir;
            d.since = now;
        } else if (now - d.since >= (dir < 0 ? 60LL : 120LL) * 1000000) {
            d.shown = std::max(0, std::min(100, d.shown + dir * 5));
            d.since = now;                        // the next step needs its own wait
        }
        return d.shown;
    }
};
#else
class Battery {
public:
    static bool Charging() { return false; }
    static int Percent() { return -1; }
    static int Display(bool) { return -1; }
};
#endif

#endif  // _BATTERY_H_
