#include "display/DisplayManager.hpp"
#include <spdlog/spdlog.h>
#include <fstream>
#include <thread>

#ifdef EPD_HARDWARE_ENABLED
extern "C" {
#include "DEV_Config.h"
#include "EPD_7in5_V2.h"
}
#endif

namespace
{
int64_t nowUnix()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

#ifdef EPD_HARDWARE_ENABLED
// pstore keeps this across a warm reset; it names the panel step a reset hit.
void pmsg(const std::string& what, const std::string& source)
{
    std::ofstream out("/dev/pmsg0");
    if (!out)
        return;
    const auto uptimeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    out << fmt::format("[{:.3f}] {} {}\n", static_cast<double>(uptimeMs) / 1000.0, what, source);
}
#endif
} // namespace

DisplayManager::DisplayManager(const AppConfig& cfg, DisplayMetricsRepository& metrics)
    : _cfg(cfg), _metrics(metrics), _logger(spdlog::default_logger()->clone("Display")),
      _power(PanelPower::Off, _logger, spdlog::level::debug)
{
    _lastDisplayTime.store(std::chrono::steady_clock::now()
        - std::chrono::seconds(_cfg.display.minRefreshSecs));
    _logger->info("DisplayManager created (mock={})", _cfg.display.mockDisplay);
}

DisplayManager::~DisplayManager()
{
#ifdef EPD_HARDWARE_ENABLED
    if (_power.state() == PanelPower::Awake)
        _hwSleep();
    if (_power.state() == PanelPower::Asleep)
    {
        _power.moveTo(PanelPower::Off);
        DEV_Module_Exit();
        _logger->info("Display hardware cleaned up");
    }
#endif
}

void DisplayManager::init()
{
    std::lock_guard lock(_hwMutex);

    if (!_cfg.display.mockDisplay)
    {
#ifdef EPD_HARDWARE_ENABLED
        if (!_hwInit())
        {
            _logger->error("Display init failed");
            return;
        }
#else
        _logger->warn("EPD hardware not available (built without ENABLE_EPD_HARDWARE)");
        return;
#endif
    }
    else
    {
        _logger->info("[mock] Display init");
    }

    _clearHw();
    if (!_cfg.display.mockDisplay)
        std::this_thread::sleep_for(std::chrono::seconds(FIRST_START_SETTLE_SECS));
}

void DisplayManager::clear(const std::stop_token st)
{
    std::lock_guard lock(_hwMutex);
    _waitMinRefresh(st);
    if (st.stop_requested())
        return;
    _clearHw();
}

void DisplayManager::clearForShutdown()
{
    std::lock_guard lock(_hwMutex);
    if (isCleared())
    {
        _logger->info("Display already cleared, skipping shutdown clear");
        return;
    }
    // No _waitMinRefresh(): shutdown is time-boxed and must not block.
    _logger->info("Clearing display before shutdown");
    _clearHw();
}

void DisplayManager::requestShutdown()
{
    // Set under _waitMtx to avoid a lost wakeup vs. a waiter about to block.
    {
        std::lock_guard lk(_waitMtx);
        _shuttingDown.store(true);
    }
    _waitCv.notify_all(); // wake any in-progress _waitMinRefresh()
}

void DisplayManager::_clearHw()
{
    if (_cfg.display.mockDisplay)
    {
        _logger->info("[mock] Display clear");
        if (!_cfg.display.mockOutputDir.empty())
            _writeMockPanel(std::vector<uint8_t>(BUFFER_SIZE, 0xFF), PanelContent::Blank, {});
        _recordScreen(PanelContent::Blank, {});
        _lastDisplayTime.store(std::chrono::steady_clock::now());
        _shown.assign(BUFFER_SIZE, 0xFF);
        _partialsInARow = 0;
        return;
    }

#ifdef EPD_HARDWARE_ENABLED
    pmsg("paint start", "clear");
    _shown.clear();
    if (!_hwInit())
        return;

    const auto t0 = std::chrono::steady_clock::now();
    const UBYTE rc = EPD_7IN5_V2_Clear();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    _lastDisplayTime.store(std::chrono::steady_clock::now());
    _hwSleep();
    pmsg("paint done", "clear");
    if (rc != 0)
    {
        _metrics.increment("epd_refresh_fail_total");
        ++_consecutiveFailures;
        _logger->error("Display clear FAILED (BUSY timeout, {} ms)", ms);
    }
    else
    {
        _metrics.increment("epd_refresh_total");
        _metrics.increment("epd_clear_total");
        _metrics.increment("epd_busy_ms_total", ms);
        _metrics.set("epd_last_refresh_ms", ms);
        _metrics.set("epd_last_refresh_at", nowUnix());
        _metrics.setIfUnset("epd_first_use_at", nowUnix());
        _consecutiveFailures = 0;
        _recordScreen(PanelContent::Blank, {});
        _shown.assign(BUFFER_SIZE, 0xFF);
        _partialsInARow = 0;
        _logger->info("Display cleared (panel refresh {} ms)", ms);
    }
#else
    _logger->warn("EPD hardware not available (built without ENABLE_EPD_HARDWARE)");
#endif
}

bool DisplayManager::displayBuffer(const std::vector<uint8_t>& buffer, const std::string& source,
                                   const std::stop_token st, const RefreshPolicy policy,
                                   const std::vector<std::string>& text)
{
    std::lock_guard lock(_hwMutex);
    if (!_readyToPaint(source, st, policy))
        return false;
    return _sendBufferHw(buffer, source, text);
}

bool DisplayManager::displayChanges(const std::vector<uint8_t>& buffer, const std::string& source,
                                    const std::stop_token st, const RefreshPolicy policy,
                                    const std::vector<std::string>& text)
{
    std::lock_guard lock(_hwMutex);
    if (buffer.size() != BUFFER_SIZE)
        return _sendBufferHw(buffer, source, text);

    const auto window = partial_refresh::changedWindow(_shown, buffer);
    const partial_refresh::Limits limits{_cfg.display.partialRefresh, _cfg.display.maxPartialRefreshes,
                                         _cfg.display.partialMaxAreaPercent};
    const auto kind = partial_refresh::choose(_shown, window, _partialsInARow, limits);
    if (kind == partial_refresh::Kind::None)
    {
        _logger->debug("Panel already shows {}, no refresh", source);
        return true;
    }
    if (!_readyToPaint(source, st, policy))
        return false;
    if (kind == partial_refresh::Kind::Full)
        return _sendBufferHw(buffer, source, text);
    return _sendPartialHw(buffer, *window, source, text);
}

bool DisplayManager::_readyToPaint(const std::string& source, const std::stop_token& st, const RefreshPolicy policy)
{
    if (policy == RefreshPolicy::Immediate)
    {
        if (const int wait = secondsUntilRefreshReady(); wait > 0)
            _logger->info("Immediate refresh for {} (min interval bypassed, {}s early)", source, wait);
    }
    else
        _waitMinRefresh(st);

    if (st.stop_requested())
    {
        _logger->debug("Display of {} cancelled", source);
        return false;
    }
    // Shutdown may have interrupted the wait; don't start a new refresh now.
    if (_shuttingDown.load())
    {
        _logger->info("Shutdown in progress, skipping display of {}", source);
        return false;
    }
    return true;
}

bool DisplayManager::paintForShutdown(const std::vector<uint8_t>& buffer, const std::string& source)
{
    std::lock_guard lock(_hwMutex);
    // No _waitMinRefresh(): like clearForShutdown, this is the one final refresh.
    _logger->info("Showing {} before shutdown", source);
    return _sendBufferHw(buffer, source);
}

bool DisplayManager::_sendBufferHw(const std::vector<uint8_t>& buffer, const std::string& source,
                                   const std::vector<std::string>& text)
{
    if (buffer.size() != BUFFER_SIZE)
    {
        _logger->error("Refusing to display {}: buffer has {} bytes, expected {}",
                       source, buffer.size(), BUFFER_SIZE);
        return false;
    }

    if (_cfg.display.mockDisplay)
    {
        _logger->info("[mock] Display: {}", source);
        if (!_cfg.display.mockOutputDir.empty())
            _writeMockPanel(buffer, PanelContent::Image, source, text);
        _recordScreen(PanelContent::Image, source);
        _lastDisplayTime.store(std::chrono::steady_clock::now());
        _shown = buffer;
        _partialsInARow = 0;
        return true;
    }

#ifdef EPD_HARDWARE_ENABLED
    pmsg("paint start", source);
    _shown.clear();
    // The driver inverts the buffer in place while sending it.
    auto painted = buffer;
    if (!_hwInit())
        return false;

    _logger->debug("Sending buffer to panel ({} bytes) and refreshing", buffer.size());
    const auto t0 = std::chrono::steady_clock::now();
    const UBYTE rc = EPD_7IN5_V2_Display(painted.data());
    const auto refreshMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    _lastDisplayTime.store(std::chrono::steady_clock::now());
    _hwSleep();
    pmsg("paint done", source);
    if (rc != 0)
    {
        _metrics.increment("epd_refresh_fail_total");
        ++_consecutiveFailures;
        _logger->error("Panel refresh FAILED (BUSY timeout, {} ms): {}", refreshMs, source);
        return false;
    }
    _metrics.increment("epd_refresh_total");
    _metrics.increment("epd_image_refresh_total");
    _metrics.increment("epd_busy_ms_total", refreshMs);
    _metrics.set("epd_last_refresh_ms", refreshMs);
    _metrics.set("epd_last_refresh_at", nowUnix());
    _metrics.setIfUnset("epd_first_use_at", nowUnix());
    _consecutiveFailures = 0;
    _recordScreen(PanelContent::Image, source);
    _shown = std::move(painted);
    _partialsInARow = 0;
    _logger->info("Displayed {} (panel refresh {} ms)", source, refreshMs);
    return true;
#else
    _logger->warn("EPD hardware not available (built without ENABLE_EPD_HARDWARE)");
    return false;
#endif
}

bool DisplayManager::_sendPartialHw(const std::vector<uint8_t>& buffer, const partial_refresh::Window& window,
                                    const std::string& source, const std::vector<std::string>& text)
{
    if (_cfg.display.mockDisplay)
    {
        _logger->info("[mock] Partial display: {} ({},{} {}x{})", source, window.x0, window.y0,
                      window.x1 - window.x0, window.y1 - window.y0);
        if (!_cfg.display.mockOutputDir.empty())
            _writeMockPanel(buffer, PanelContent::Image, source, text, true);
        _recordScreen(PanelContent::Image, source);
        _lastDisplayTime.store(std::chrono::steady_clock::now());
        _shown = buffer;
        ++_partialsInARow;
        return true;
    }

#ifdef EPD_HARDWARE_ENABLED
    constexpr int kRowBytes = WIDTH / 8;
    const int windowBytes = (window.x1 - window.x0) / 8;
    std::vector<uint8_t> before, after;
    before.reserve(static_cast<size_t>(windowBytes) * (window.y1 - window.y0));
    after.reserve(before.capacity());
    for (int y = window.y0; y < window.y1; ++y)
    {
        const auto row = static_cast<size_t>(y) * kRowBytes + window.x0 / 8;
        before.insert(before.end(), _shown.begin() + row, _shown.begin() + row + windowBytes);
        after.insert(after.end(), buffer.begin() + row, buffer.begin() + row + windowBytes);
    }

    pmsg("partial start", source);
    _shown.clear();
    if (!_hwInit(true))
        return false;

    const auto t0 = std::chrono::steady_clock::now();
    const UBYTE rc = EPD_7IN5_V2_Display_PartOld(before.data(), after.data(), window.x0, window.y0, window.x1,
                                                 window.y1);
    const auto refreshMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    _lastDisplayTime.store(std::chrono::steady_clock::now());
    _hwSleep();
    pmsg("partial done", source);
    if (rc != 0)
    {
        _metrics.increment("epd_refresh_fail_total");
        ++_consecutiveFailures;
        _logger->error("Partial panel refresh FAILED (BUSY timeout, {} ms): {}", refreshMs, source);
        return false;
    }
    _metrics.increment("epd_partial_refresh_total");
    _metrics.increment("epd_busy_ms_total", refreshMs);
    _metrics.set("epd_last_refresh_at", nowUnix());
    _consecutiveFailures = 0;
    _recordScreen(PanelContent::Image, source);
    _shown = buffer;
    ++_partialsInARow;
    _logger->info("Displayed {} as a partial refresh of {}x{} at {},{} ({} ms)", source, window.x1 - window.x0,
                  window.y1 - window.y0, window.x0, window.y0, refreshMs);
    return true;
#else
    _logger->warn("EPD hardware not available (built without ENABLE_EPD_HARDWARE)");
    return false;
#endif
}

void DisplayManager::sleep()
{
    std::lock_guard lock(_hwMutex);
    if (_cfg.display.mockDisplay)
    {
        _logger->info("[mock] Display sleep");
        return;
    }

    _hwSleep();
}

void DisplayManager::_hwSleep()
{
#ifdef EPD_HARDWARE_ENABLED
    if (_power.state() != PanelPower::Awake)
        return;
    EPD_7IN5_V2_Sleep();
    _power.moveTo(PanelPower::Asleep);
#endif
}

nlohmann::json DisplayManager::healthSnapshot() const
{
    // Deliberately no _hwMutex (held for the whole multi-second refresh cycle):
    // metric reads use the repository mutex, the failure streak is atomic.
    const auto metrics = _metrics.all();
    const int failures = _consecutiveFailures.load(std::memory_order_relaxed);

    nlohmann::json j;
    for (const auto& [key, value] : metrics)
        j[key] = value;

    const auto it = metrics.find("epd_refresh_total");
    const int64_t refreshes = (it != metrics.end()) ? it->second : 0;

    // No panel sensor: health derives from the consecutive-failure streak.
    j["consecutive_failures"] = failures;
    j["rated_refreshes"] = RATED_REFRESHES;
    j["wear_percent"] = static_cast<double>(refreshes) / RATED_REFRESHES * 100.0;
    j["health"] = std::string(toString(panelHealth(failures)));
    return j;
}

bool DisplayManager::_hwInit(const bool partial)
{
#ifdef EPD_HARDWARE_ENABLED
    if (_power.state() == PanelPower::Off)
        pmsg("panel power on", "init");
    if (_power.state() == PanelPower::Off && DEV_Module_Init() != 0)
    {
        _metrics.increment("epd_poweron_fail_total");
        ++_consecutiveFailures;
        _logger->error("DEV_Module_Init failed");
        return false;
    }
    if (_power.state() == PanelPower::Off)
        pmsg("panel power is on", "init");
    _power.moveTo(PanelPower::Awake);
    const auto t0 = std::chrono::steady_clock::now();
    if ((partial ? EPD_7IN5_V2_Init_Part() : EPD_7IN5_V2_Init()) != 0)
    {
        _metrics.increment("epd_poweron_fail_total");
        ++_consecutiveFailures;
        _logger->error("Panel init failed (power-on BUSY timeout)");
        _hwSleep();
        return false;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    _metrics.increment("epd_poweron_total");
    _logger->debug("Panel init done (reset + power-on, {} ms)", ms);
    return true;
#else
    _logger->warn("EPD hardware not available (built without ENABLE_EPD_HARDWARE)");
    return false;
#endif
}

int DisplayManager::secondsUntilRefreshReady() const
{
    const auto elapsed = std::chrono::steady_clock::now() - _lastDisplayTime.load();
    const auto minRefresh = std::chrono::seconds(_cfg.display.minRefreshSecs);
    if (elapsed >= minRefresh)
        return 0;
    return static_cast<int>(
        std::chrono::ceil<std::chrono::seconds>(minRefresh - elapsed).count());
}

void DisplayManager::_waitMinRefresh(const std::stop_token& st) const
{
    const auto elapsed = std::chrono::steady_clock::now() - _lastDisplayTime.load();
    const auto minRefresh = std::chrono::seconds(_cfg.display.minRefreshSecs);
    if (elapsed >= minRefresh)
        return;

    const auto remaining = minRefresh - elapsed;
    _logger->info("Waiting {}s for minimum refresh interval",
                  std::chrono::duration_cast<std::chrono::seconds>(remaining).count());
    // Interruptible (shutdown or the caller's stop wakes us): called with _hwMutex held, so a
    // plain sleep would pin the bus and stall shutdown.
    std::stop_callback onStop(st, [this]
    {
        std::lock_guard lk(_waitMtx);
        _waitCv.notify_all();
    });
    std::unique_lock lk(_waitMtx);
    _waitCv.wait_for(lk, remaining, [this, &st] { return _shuttingDown.load() || st.stop_requested(); });
}

ScreenSnapshot DisplayManager::screenSnapshot() const
{
    std::lock_guard lk(_screenMtx);
    return _screen;
}

void DisplayManager::_recordScreen(const PanelContent content, const std::string& source)
{
    _content.store(content);
    std::lock_guard lk(_screenMtx);
    _screen = {content, source, _screen.seq + 1, nowUnix()};
}

void DisplayManager::_writeMockPanel(const std::vector<uint8_t>& buffer, const PanelContent content,
                                     const std::string& source, const std::vector<std::string>& text,
                                     const bool partial)
{
    const std::filesystem::path dir(_cfg.display.mockOutputDir);
    std::filesystem::create_directories(dir);

    // PBM stores 1 = black, the panel buffer 1 = white.
    {
        std::ofstream pbm(dir / "panel.pbm.tmp", std::ios::binary);
        pbm << "P4\n" << WIDTH << " " << HEIGHT << "\n";
        for (const uint8_t b : buffer)
            pbm.put(static_cast<char>(~b));
    }
    std::filesystem::rename(dir / "panel.pbm.tmp", dir / "panel.pbm");

    {
        std::ofstream meta(dir / "panel.json.tmp");
        meta << nlohmann::json{{"state", std::string(toString(content))}, {"source", source}, {"seq", ++_mockSeq},
                               {"text", text}, {"refresh", partial ? "partial" : "full"}}
            .dump();
    }
    std::filesystem::rename(dir / "panel.json.tmp", dir / "panel.json");

    if (partial)
        _metrics.increment("epd_partial_refresh_total");
    else
    {
        _metrics.increment("epd_refresh_total");
        _metrics.increment(content == PanelContent::Image ? "epd_image_refresh_total" : "epd_clear_total");
    }
    _metrics.set("epd_last_refresh_at", nowUnix());
    _metrics.setIfUnset("epd_first_use_at", nowUnix());
}
