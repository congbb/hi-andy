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

#ifndef BATTERY_DIVIDER
#define BATTERY_DIVIDER 2.0f   // battery voltage = pin voltage x this
#endif

class Battery {
    struct St { bool charging = false; float prev = 0; float smooth = 0; bool have = false; };
    static St& State() { static St st; return st; }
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
        float volts = mv * BATTERY_DIVIDER / 1000.0f;
        St& st = State();
        if (!st.have) {
            st.have = true;
            st.prev = st.smooth = volts;
        } else {
            float jump = volts - st.prev;           // sampled every ~5 s
            if (jump >= 0.07f) {                    // USB plugged in
                st.charging = true;
                st.smooth = volts;
            } else if (jump <= -0.07f) {            // USB pulled out (or a heavy load started)
                st.charging = false;
                st.smooth = volts;
            } else {
                st.smooth = st.smooth * 0.7f + volts * 0.3f;
            }
            st.prev = volts;
        }
        if (st.smooth >= 4.22f) st.charging = true;  // above what a resting cell can show
        volts = st.smooth;
        // While charging the cell voltage is pushed up by the charger; take that off.
        // Measured: 65% -> 58% and 85% -> 75% when unplugged, so the lift is about 0.19 V and stays that
        // way until nearly full. Only fade it out between 4.15 V and 4.22 V (end of charge).
        if (st.charging) {
            float lift = 0.19f;
            if (volts > 4.15f) lift = volts >= 4.22f ? 0.05f : 0.19f - (volts - 4.15f) * 2.0f;
            volts -= lift;
        }
        // Single lithium cell, resting voltage to percent.
        static const float v[] = {3.30f, 3.50f, 3.60f, 3.70f, 3.80f, 3.90f, 4.00f, 4.10f, 4.20f};
        static const int p[] = {0, 5, 12, 25, 45, 62, 78, 92, 100};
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

    // Three steps for the screen: 2 = green (plenty), 1 = yellow (charge soon), 0 = red (almost empty),
    // -1 = no reading. The ADC only sees the cell voltage, which sags whenever the speaker or Wi-Fi draws
    // current, so a percent number jumps around. The steps use wide gaps between going down and coming
    // back up, a new step must hold for a minute before it shows, and readings taken while sound is
    // playing are skipped (up to 15 min, so a long music session still warns about a flat battery).
    static int Level(bool busy) {
        struct L { int level = -1; int cand = -1; int64_t cand_since = 0; int64_t busy_since = 0; };
        static L l;
        const int64_t now = esp_timer_get_time();
        if (busy) {
            if (!l.busy_since) l.busy_since = now;
            if (l.level >= 0 && now - l.busy_since < 15LL * 60 * 1000000) return l.level;
        } else {
            l.busy_since = 0;
        }
        const int pct = Percent();
        if (pct < 0) return -1;
        if (l.level < 0) {
            l.level = pct >= 40 ? 2 : (pct >= 15 ? 1 : 0);
            return l.level;
        }
        int want = l.level;
        if (l.level == 2) {
            if (pct < 35) want = pct < 12 ? 0 : 1;
        } else if (l.level == 1) {
            if (pct >= 45) want = 2;
            else if (pct < 12) want = 0;
        } else if (pct >= 18) {
            want = pct >= 45 ? 2 : 1;
        }
        if (want == l.level) {
            l.cand = -1;
            return l.level;
        }
        if (want != l.cand) {
            l.cand = want;
            l.cand_since = now;
        } else if (now - l.cand_since >= 60LL * 1000000) {
            l.level = want;
            l.cand = -1;
        }
        return l.level;
    }
};
#else
class Battery {
public:
    static bool Charging() { return false; }
    static int Percent() { return -1; }
    static int Level(bool) { return -1; }
};
#endif

#endif  // _BATTERY_H_
