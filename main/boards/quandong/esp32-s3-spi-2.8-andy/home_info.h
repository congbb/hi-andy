#ifndef _HOME_INFO_H_
#define _HOME_INFO_H_

#include <ctime>
#include <mutex>
#include <string>

// Weather, air quality, lunar date and holiday countdown for the idle screen. Everything comes from
// one call to the Hi Andy relay (GET /info): the relay works out the city from this board's public IP
// (or from the city the user set by voice), so the data follows the board wherever it is plugged in.
struct HomeData {
    bool valid = false;
    std::string city;
    int utc = 25200;            // seconds east of UTC at the board's location
    int y = 0, m = 0, d = 0;    // local date when the data was made
    int lunar_d = 0, lunar_m = 0, lunar_y = 0, lunar_leap = 0;
    std::string can_chi;        // e.g. "Bính Ngọ"
    std::string holiday;
    int holiday_days = -1;
    bool has_wx = false;
    int temp = 0, feels = 0, hum = 0, icon = 2, is_day = 1;
    std::string desc;
    int pop3 = 0, rain_in = -1, uv = 0, tmax = 0, tmin = 0;
    int aqi = -1, aqi_lv = -1;
    uint32_t version = 0;       // grows each time fresh data arrives
};

class HomeInfo {
public:
    static HomeInfo& GetInstance();
    void Start();                         // starts the background refresh task (call once)
    HomeData Get();                       // copy of the latest data
    void RequestRefresh();                // fetch again soon (new day, city changed)
    static void SetCity(const std::string& city);   // empty = detect automatically
    static std::string City();

private:
    HomeInfo() = default;
    static void TaskEntry(void* arg);
    void Run();
    bool FetchOnce();

    std::mutex mutex_;
    HomeData data_;
    volatile bool refresh_ = true;
    volatile int64_t last_ok_ = 0;
    bool started_ = false;
};

#endif  // _HOME_INFO_H_
