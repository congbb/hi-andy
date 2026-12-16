#ifndef _PLANNER_H_
#define _PLANNER_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Alarms and kitchen timers, set by voice through MCP tools. Alarms are kept in flash, timers are not.
// When one goes off the device rings (a short sound every few seconds, up to a minute) and the idle
// screen shows an alert; the BOOT button, or "turn off the alarm" by voice, silences it.
class Planner {
public:
    static Planner& GetInstance();
    void Start();   // load saved alarms and start the one-second clock
    static void RegisterMcpTools();

    std::string AddAlarm(int hour, int minute, const std::string& label, const std::string& repeat);
    std::string AddTimer(int seconds, const std::string& label);
    std::string ListJson();
    std::string Cancel(int id);          // id 0 = every alarm
    std::string CancelTimers();
    bool Ringing() const { return ringing_; }
    void StopRinging();
    void RingFor(const std::string& title, const std::string& sub, int seconds);   // e.g. a print is done

    // For the screen: text such as "Hẹn giờ 04:32" or "Báo thức 06:30" (empty when nothing is set).
    std::string StatusText();

private:
    Planner() = default;
    struct Alarm {
        int id;
        int hour, minute;
        uint8_t days;       // bit 0 = Monday .. bit 6 = Sunday; 0 = once
        std::string label;
        int last_fired = -1;  // day-of-year*1440 + minute, so it fires once per minute
    };
    struct Timer {
        int id;
        int64_t end_us;
        std::string label;
    };

    static void OnTick(void* arg);
    void Tick();
    void Ring(const std::string& title, const std::string& sub, int seconds);
    void Load();
    void Save();

    std::mutex mutex_;
    std::vector<Alarm> alarms_;
    std::vector<Timer> timers_;
    int next_id_ = 1;
    volatile bool ringing_ = false;
    int64_t ring_until_us_ = 0;
    int64_t next_sound_us_ = 0;
    bool started_ = false;
};

#endif  // _PLANNER_H_
