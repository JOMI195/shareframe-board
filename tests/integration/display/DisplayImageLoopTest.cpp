#include "display/DisplayManager.hpp"
#include "display/PanelBadge.hpp"
#include "display/PhotoRenderer.hpp"
#include "repository/DisplayMetricsRepository.hpp"
#include "settings/RuntimeSettings.hpp"
#include "support/ImageFixture.hpp"
#include "support/Wait.hpp"
#include "task/DisplayImageLoop.hpp"
#include <fstream>
#include <gtest/gtest.h>

using namespace std::chrono_literals;

namespace
{
class DisplayImageLoopTest : public ::testing::Test, protected ImageFixture
{
protected:
    DisplayImageLoopTest()
    {
        cfg.display.mockDisplay = true;
        cfg.display.minRefreshSecs = 0;
        cfg.display.mockOutputDir = (db.dir() / "panel").string();
        cfg.display.defaultImagesPath = std::string(SHAREFRAME_ASSETS_DIR) + "/image/default";
        cfg.display.defaultImagesSavePath = (db.dir() / "default-images").string();
        // The migrated DB holds new pictures back from 1 to 6, whatever the wall clock says here.
        settings.setNightMode(false, 1, 6, 3600, NightStyle::Slower);
    }

    void TearDown() override
    {
        loop.stop();
        bus.stop();
    }

    void start()
    {
        loop.subscribe();
        loop.start();
        bus.start();
    }

    nlohmann::json panel() const
    {
        std::ifstream f(std::filesystem::path(cfg.display.mockOutputDir) / "panel.json");
        try
        {
            if (f)
                return nlohmann::json::parse(f);
        }
        catch (...)
        {
        }
        return nlohmann::json::object();
    }

    int64_t seq() const { return panel().value("seq", int64_t{0}); }
    std::string source() const { return panel().value("source", ""); }
    bool cleared() const { return panel().value("state", "") == "cleared"; }

    std::vector<uint8_t> shownBuffer() const
    {
        std::ifstream f(std::filesystem::path(cfg.display.mockOutputDir) / "panel.pbm", std::ios::binary);
        const std::string pbm{std::istreambuf_iterator<char>(f), {}};
        // PBM stores black as 1, the panel buffer as 0.
        std::vector<uint8_t> shown(pbm.end() - DisplayManager::BUFFER_SIZE, pbm.end());
        for (auto& byte : shown)
            byte = ~byte;
        return shown;
    }

    SettingsRepository settingsRepo{db.get()};
    RuntimeSettings settings{settingsRepo, cfg};
    DisplayMetricsRepository metrics{db.get()};
    DisplayManager display{cfg, metrics};
    DisplayImageLoop loop{bus, cfg, repo, display, settings};
};
}

TEST_F(DisplayImageLoopTest, ShowsDefaultImagesWithoutUserPictures)
{
    start();
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "").find("/image/default/") != std::string::npos; }));
    EXPECT_TRUE(loop.isReady());
}

TEST_F(DisplayImageLoopTest, TheOwnersDefaultImagesReplaceTheBundledOnes)
{
    const std::filesystem::path own = cfg.display.defaultImagesSavePath;
    std::filesystem::create_directories(own);
    for (const auto* name : {"a.jpg", "b.jpg", "c.jpg"})
        std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg",
                                   own / name);
    start();

    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    EXPECT_EQ(std::filesystem::path(source()).parent_path(), own);
}

TEST_F(DisplayImageLoopTest, SkipAdvancesToNextDefaultImage)
{
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    const auto first = panel();
    bus.publish<Topic::SKIP_IMAGE>({});
    ASSERT_TRUE(waitFor([&] { return seq() > first["seq"].get<int64_t>(); }));
    EXPECT_NE(panel()["source"], first["source"]);
}

TEST_F(DisplayImageLoopTest, StoppedSlideshowLeavesDefaultImageAlone)
{
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));

    bus.publish<Topic::SET_SLIDESHOW_ACTIVE>({false});
    ASSERT_TRUE(waitFor([&] { return !settings.isSlideshowActive(); }));
    std::this_thread::sleep_for(200ms);
    const auto stoppedAt = seq();

    std::this_thread::sleep_for(1s);
    EXPECT_EQ(seq(), stoppedAt) << "panel repainted while the slideshow was stopped";
    EXPECT_EQ(loop.secondsUntilNext(), -1);
}

TEST_F(DisplayImageLoopTest, UserPictureReplacesDefaultImage)
{
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));

    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    bus.publish<Topic::IMAGE_NEW>(42);

    EXPECT_TRUE(waitFor([&] { return panel().value("source", "") == picture.string(); }));
}

// Without samples the loop used to sleep through a first picture, and a skip made it spin.
TEST_F(DisplayImageLoopTest, EmptyFrameWaitsQuietlyAndShowsTheFirstPictureAtOnce)
{
    cfg.display.defaultImagesPath = (db.dir() / "no-samples").string();
    settings.setDisplayInterval(10);
    start();
    ASSERT_TRUE(waitFor([&] { return loop.secondsUntilNext() >= 0; }));

    bus.publish<Topic::SKIP_IMAGE>({});
    std::this_thread::sleep_for(1500ms);
    EXPECT_LE(loop.secondsUntilNext(), 8) << "the loop keeps starting its wait over";

    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    bus.publish<Topic::IMAGE_NEW>(42);

    EXPECT_TRUE(waitFor([&] { return source() == picture.string(); }));
}

// Stored pictures whose files are all gone used to spin the loop and leave the boot logo up.
TEST_F(DisplayImageLoopTest, PicturesWithoutAFileGiveWayToTheSamples)
{
    repo.save({42, "alice", db.dir() / "gone.jpg", std::time(nullptr) + 3600});
    start();

    EXPECT_TRUE(waitFor([&] { return source().find("/image/default/") != std::string::npos; }));
    EXPECT_TRUE(waitFor([&] { return !loop.isRefreshing() && loop.secondsUntilNext() > 0; }));
}

TEST_F(DisplayImageLoopTest, RemovingTheShownPictureMovesOn)
{
    for (const int64_t id : {1, 2})
    {
        const auto path = db.dir() / (std::to_string(id) + ".jpg");
        std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", path);
        repo.save({id, "alice", path, std::time(nullptr) + 3600});
    }
    start();
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/1.jpg"); }));

    repo.remove(1);
    bus.publish<Topic::IMAGE_REMOVED>({1});
    EXPECT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/2.jpg"); }));
}

TEST_F(DisplayImageLoopTest, PlaybackOrderDecidesWhichPictureComesNext)
{
    for (const auto& [id, receivedAt] : std::vector<std::pair<int64_t, int64_t>>{{1, 100}, {2, 300}, {3, 200}})
    {
        const auto path = db.dir() / (std::to_string(id) + ".jpg");
        std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", path);
        repo.save({id, "alice", path, std::time(nullptr) + 3600, receivedAt});
    }
    settings.setPlaybackOrder(PlaybackMode::NewestFirst, {});
    start();
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/2.jpg"); }));
    EXPECT_TRUE(waitFor([&] { return loop.currentImageId() == 2; }));

    bus.publish<Topic::SKIP_IMAGE>({});
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/3.jpg"); }));

    bus.publish<Topic::UPDATE_PLAYBACK_ORDER>({PlaybackMode::Custom, {3, 2, 1}});
    ASSERT_TRUE(waitFor([&] { return settings.getPlaybackMode() == PlaybackMode::Custom; }));
    bus.publish<Topic::SKIP_IMAGE>({});
    EXPECT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/2.jpg"); }));
}

TEST_F(DisplayImageLoopTest, ShowNowPaintsTheRequestedPictureAndContinuesFromIt)
{
    for (const int64_t id : {1, 2, 3})
    {
        const auto path = db.dir() / (std::to_string(id) + ".jpg");
        std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", path);
        repo.save({id, "alice", path, std::time(nullptr) + 3600, id * 100});
    }
    start();
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/1.jpg"); }));

    bus.publish<Topic::SHOW_IMAGE>({3});
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/3.jpg"); }));
    EXPECT_TRUE(waitFor([&] { return loop.currentImageId() == 3; }));

    bus.publish<Topic::SKIP_IMAGE>({});
    EXPECT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/1.jpg"); }));
}

TEST_F(DisplayImageLoopTest, ShowNowOfAVanishedPictureFallsBackToTheNextOne)
{
    for (const int64_t id : {1, 2})
    {
        const auto path = db.dir() / (std::to_string(id) + ".jpg");
        std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", path);
        repo.save({id, "alice", path, std::time(nullptr) + 3600, id * 100});
    }
    start();
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/1.jpg"); }));

    bus.publish<Topic::SHOW_IMAGE>({99});
    EXPECT_TRUE(waitFor([&] { return panel().value("source", "").ends_with("/2.jpg"); }));
}

TEST_F(DisplayImageLoopTest, HeldPhotosCarryANightBadge)
{
    cfg.display.boldFontPath = std::string(SHAREFRAME_ASSETS_DIR) + "/font/DejaVuSans-Bold.ttf";
    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/default/sample_2.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    const int endHour = (local.tm_hour + 2) % 24;
    settings.setNightMode(true, local.tm_hour, endHour, 3600, NightStyle::Hold);
    start();
    ASSERT_TRUE(waitFor([&] { return panel().value("source", "") == picture.string(); }));
    loop.stop();

    const auto shown = shownBuffer();
    const auto plain = PhotoRenderer::render(picture);
    auto badged = plain;
    panel_badge::draw(badged, cfg.display.boldFontPath, panel_badge::nightText(endHour),
                      panel_badge::Corner::BottomRight);
    EXPECT_NE(shown, plain);
    EXPECT_EQ(shown, badged);
}

TEST_F(DisplayImageLoopTest, SenderBadgeOnlyNamesWhoSentTheUserPicture)
{
    cfg.display.boldFontPath = std::string(SHAREFRAME_ASSETS_DIR) + "/font/DejaVuSans-Bold.ttf";
    start();
    bus.publish<Topic::UPDATE_CUSTOMIZATION>({true});
    ASSERT_TRUE(waitFor([&] { return settings.isShowSender() && seq() >= 1; }));

    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/default/sample_2.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    bus.publish<Topic::IMAGE_NEW>(42);
    ASSERT_TRUE(waitFor([&] { return source() == picture.string(); }));
    loop.stop();

    auto badged = PhotoRenderer::render(picture);
    panel_badge::draw(badged, cfg.display.boldFontPath, "alice", panel_badge::Corner::TopRight);
    EXPECT_EQ(shownBuffer(), badged);
}

TEST_F(DisplayImageLoopTest, SamplesCarryTheNoImagesNoteAtANewSpotEachTime)
{
    cfg.display.boldFontPath = std::string(SHAREFRAME_ASSETS_DIR) + "/font/DejaVuSans-Bold.ttf";
    const auto noteBounds = [&]
    {
        const auto shown = shownBuffer();
        const auto plain = PhotoRenderer::render(source());
        panel_text::Rect r{DisplayManager::WIDTH, DisplayManager::HEIGHT, 0, 0};
        for (int i = 0; i < DisplayManager::WIDTH * DisplayManager::HEIGHT; ++i)
            if ((shown[i / 8] ^ plain[i / 8]) & (0x80 >> (i % 8)))
            {
                const int x = i % DisplayManager::WIDTH;
                const int y = i / DisplayManager::WIDTH;
                r = {std::min(r.x0, x), std::min(r.y0, y), std::max(r.x1, x + 1), std::max(r.y1, y + 1)};
            }
        return r;
    };
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    const auto first = noteBounds();
    ASSERT_LT(first.x0, first.x1) << "sample shown without the note";
    EXPECT_GE(first.x0, panel_text::SAFE_AREA.x0);
    EXPECT_LE(first.y1, panel_text::SAFE_AREA.y1);
    const auto clearOfNightBadge = [](const panel_text::Rect& r)
    {
        const auto night = panel_badge::area(panel_badge::Corner::BottomRight);
        return r.x1 <= night.x0 || night.x1 <= r.x0 || r.y1 <= night.y0 || night.y1 <= r.y0;
    };
    EXPECT_TRUE(clearOfNightBadge(first));

    bus.publish<Topic::SKIP_IMAGE>({});
    ASSERT_TRUE(waitFor([&] { return seq() >= 2; }));
    loop.stop();
    const auto second = noteBounds();
    ASSERT_LT(second.x0, second.x1);
    EXPECT_TRUE(clearOfNightBadge(second));
    EXPECT_TRUE(second.x1 <= first.x0 || first.x1 <= second.x0 || second.y1 <= first.y0 || first.y1 <= second.y0)
        << "note stayed in place";
}

TEST_F(DisplayImageLoopTest, ReportsRefreshingOnlyWhilePainting)
{
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    EXPECT_TRUE(waitFor([&] { return !loop.isRefreshing(); }));
}

TEST_F(DisplayImageLoopTest, PaintWaitingForThePanelCountsAsRefreshing)
{
    cfg.display.minRefreshSecs = 3600;
    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    start();

    EXPECT_TRUE(waitFor([&] { return loop.isRefreshing(); }));
    EXPECT_EQ(seq(), 0);
}

TEST_F(DisplayImageLoopTest, DailyClearRepaintsTheCurrentPictureAfterTheRefreshInterval)
{
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    const auto shown = source();

    display.clear();
    cfg.display.minRefreshSecs = 1;
    bus.publish<Topic::SCHEDULED_CLEAR>({});
    std::this_thread::sleep_for(300ms);
    EXPECT_TRUE(cleared()) << "repainted inside the refresh interval";
    EXPECT_TRUE(waitFor([&] { return !cleared() && seq() > 0; }, 3000ms));
    EXPECT_EQ(source(), shown);
}

TEST_F(DisplayImageLoopTest, DailyClearLeavesTheRepaintToAPictureDueFirst)
{
    settings.setDisplayInterval(2);
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    const auto shown = source();

    display.clear();
    cfg.display.minRefreshSecs = 4;
    bus.publish<Topic::SCHEDULED_CLEAR>({});
    ASSERT_TRUE(waitFor([&] { return !cleared(); }, 6000ms));
    EXPECT_NE(source(), shown);
}

TEST_F(DisplayImageLoopTest, DailyClearLeavesAStoppedSlideshowBlank)
{
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    bus.publish<Topic::SET_SLIDESHOW_ACTIVE>({false});
    ASSERT_TRUE(waitFor([&] { return !settings.isSlideshowActive(); }));

    display.clear();
    bus.publish<Topic::SCHEDULED_CLEAR>({});
    std::this_thread::sleep_for(500ms);
    EXPECT_TRUE(cleared());
}

// A picture the decoder cannot read used to hold the panel for a whole interval, every round.
TEST_F(DisplayImageLoopTest, AnUnreadablePictureIsPassedOverForGood)
{
    settings.setDisplayInterval(3600);
    const auto broken = db.dir() / "1.jpg";
    std::ofstream(broken) << "not a picture";
    repo.save({1, "alice", broken, std::time(nullptr) + 3600});
    const auto good = db.dir() / "2.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/loading/logo-frame-generic-shareframe.jpg", good);
    repo.save({2, "bob", good, std::time(nullptr) + 3600});
    start();

    ASSERT_TRUE(waitFor([&] { return source() == good.string(); }));
    const auto shown = seq();
    bus.publish<Topic::SKIP_IMAGE>({});
    ASSERT_TRUE(waitFor([&] { return seq() > shown; }));
    EXPECT_EQ(source(), good.string()) << "the unreadable one came back";
}

namespace
{
std::vector<uint8_t> withWifiOff(std::vector<uint8_t> buffer)
{
    panel_badge::drawWifiOff(buffer);
    return buffer;
}
}

TEST_F(DisplayImageLoopTest, GoingOfflineAndBackOnlyRefreshesTheWifiSign)
{
    cfg.display.boldFontPath = std::string(SHAREFRAME_ASSETS_DIR) + "/font/DejaVuSans-Bold.ttf";
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    const auto online = shownBuffer();
    const auto shown = source();

    bus.publish<Topic::AP_SETUP_STATE>({.offline = true});
    ASSERT_TRUE(waitFor([&] { return seq() == 2; }));
    EXPECT_EQ(panel().value("refresh", ""), "partial");
    EXPECT_EQ(source(), shown);
    EXPECT_EQ(shownBuffer(), withWifiOff(online)) << "the sample's note stays where it was";

    bus.publish<Topic::AP_SETUP_STATE>({});
    ASSERT_TRUE(waitFor([&] { return seq() == 3; }));
    EXPECT_EQ(panel().value("refresh", ""), "partial");
    EXPECT_EQ(shownBuffer(), online);
    EXPECT_EQ(metrics.get("epd_partial_refresh_total"), 2);
}

TEST_F(DisplayImageLoopTest, EveryPictureShownOfflineCarriesTheWifiSign)
{
    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/default/sample_2.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    loop.subscribe();
    bus.publish<Topic::AP_SETUP_STATE>({.offline = true});
    loop.start();
    bus.start();

    ASSERT_TRUE(waitFor([&] { return source() == picture.string(); }));
    EXPECT_EQ(shownBuffer(), withWifiOff(PhotoRenderer::render(picture)));
    bus.publish<Topic::SKIP_IMAGE>({});
    ASSERT_TRUE(waitFor([&] { return seq() >= 2; }));
    EXPECT_EQ(shownBuffer(), withWifiOff(PhotoRenderer::render(picture)));
    EXPECT_EQ(metrics.get("epd_partial_refresh_total"), 0);
}

TEST_F(DisplayImageLoopTest, AnOutageOverBeforeThePanelMayRefreshLeavesItAlone)
{
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    cfg.display.minRefreshSecs = 1;

    bus.publish<Topic::AP_SETUP_STATE>({.offline = true});
    bus.publish<Topic::AP_SETUP_STATE>({});
    std::this_thread::sleep_for(1500ms);
    EXPECT_EQ(seq(), 1);
}

TEST_F(DisplayImageLoopTest, TheWifiSignWaitsForTheNextPictureWhenThatComesFirst)
{
    settings.setDisplayInterval(2);
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    const auto shown = source();
    cfg.display.minRefreshSecs = 4;

    bus.publish<Topic::AP_SETUP_STATE>({.offline = true});
    ASSERT_TRUE(waitFor([&] { return source() != shown; }, 6000ms));
    EXPECT_EQ(panel().value("refresh", ""), "full");
    EXPECT_EQ(metrics.get("epd_partial_refresh_total"), 0);
    EXPECT_EQ(shownBuffer(), withWifiOff(shownBuffer())) << "the new picture has the sign";
}

namespace
{
std::vector<uint8_t> withBadge(std::vector<uint8_t> buffer, const AppConfig& cfg, const std::string& text,
                               const panel_badge::Corner corner)
{
    panel_badge::draw(buffer, cfg.display.boldFontPath, text, corner);
    return buffer;
}
}

TEST_F(DisplayImageLoopTest, TogglingTheSenderOnlyRefreshesItsBadge)
{
    cfg.display.boldFontPath = std::string(SHAREFRAME_ASSETS_DIR) + "/font/DejaVuSans-Bold.ttf";
    settings.setShowSender(false);
    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/default/sample_2.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    start();
    ASSERT_TRUE(waitFor([&] { return source() == picture.string(); }));
    const auto shown = seq();
    const auto plain = PhotoRenderer::render(picture);

    bus.publish<Topic::UPDATE_CUSTOMIZATION>({true});
    ASSERT_TRUE(waitFor([&] { return seq() == shown + 1; }));
    EXPECT_EQ(panel().value("refresh", ""), "partial");
    EXPECT_EQ(shownBuffer(), withBadge(plain, cfg, "alice", panel_badge::Corner::TopRight));

    bus.publish<Topic::UPDATE_CUSTOMIZATION>({false});
    ASSERT_TRUE(waitFor([&] { return seq() == shown + 2; }));
    EXPECT_EQ(panel().value("refresh", ""), "partial");
    EXPECT_EQ(shownBuffer(), plain);
}

TEST_F(DisplayImageLoopTest, TheSenderSettingLeavesASampleAlone)
{
    settings.setShowSender(false);
    start();
    ASSERT_TRUE(waitFor([&] { return seq() >= 1; }));
    const auto shown = seq();

    bus.publish<Topic::UPDATE_CUSTOMIZATION>({true});
    ASSERT_TRUE(waitFor([&] { return settings.isShowSender(); }));
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(seq(), shown);
}

TEST_F(DisplayImageLoopTest, ANightHoldBadgesTheHeldPictureAndKeepsItUntilMorning)
{
    cfg.display.boldFontPath = std::string(SHAREFRAME_ASSETS_DIR) + "/font/DejaVuSans-Bold.ttf";
    settings.setDisplayInterval(600);
    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/default/sample_2.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    settings.setShowSender(false);
    start();
    ASSERT_TRUE(waitFor([&] { return source() == picture.string(); }));
    const auto shown = seq();
    const auto plain = PhotoRenderer::render(picture);

    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    const int endHour = (local.tm_hour + 2) % 24;
    bus.publish<Topic::UPDATE_NIGHT_MODE>({true, local.tm_hour, endHour, 3600, NightStyle::Hold});
    ASSERT_TRUE(waitFor([&] { return seq() == shown + 1; }));
    EXPECT_EQ(panel().value("refresh", ""), "partial");
    EXPECT_EQ(source(), picture.string());
    EXPECT_EQ(shownBuffer(), withBadge(plain, cfg, panel_badge::nightText(endHour), panel_badge::Corner::BottomRight));
    EXPECT_GT(loop.secondsUntilNext(), 3600) << "the picture still changes on the day interval";

    const int laterEnd = (endHour + 1) % 24;
    bus.publish<Topic::UPDATE_NIGHT_MODE>({true, local.tm_hour, laterEnd, 3600, NightStyle::Hold});
    ASSERT_TRUE(waitFor([&] { return seq() == shown + 2; }));
    EXPECT_EQ(panel().value("refresh", ""), "partial");
    const auto badged = withBadge(plain, cfg, panel_badge::nightText(laterEnd), panel_badge::Corner::BottomRight);
    EXPECT_EQ(shownBuffer(), badged);

    display.clear();
    bus.publish<Topic::SCHEDULED_CLEAR>({});
    ASSERT_TRUE(waitFor([&] { return !cleared() && seq() > shown + 2; }));
    EXPECT_EQ(panel().value("refresh", ""), "full") << "the daily clear leaves no ghost of a partial refresh";
    EXPECT_EQ(shownBuffer(), badged);
}

TEST_F(DisplayImageLoopTest, CallingOffANightHoldRemovesTheBadgeAndResumesTheInterval)
{
    cfg.display.boldFontPath = std::string(SHAREFRAME_ASSETS_DIR) + "/font/DejaVuSans-Bold.ttf";
    settings.setDisplayInterval(1);
    settings.setShowSender(false);
    const auto picture = db.dir() / "user.jpg";
    std::filesystem::copy_file(std::string(SHAREFRAME_ASSETS_DIR) + "/image/default/sample_2.jpg", picture);
    repo.save({42, "alice", picture, std::time(nullptr) + 3600});
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    settings.setNightMode(true, local.tm_hour, (local.tm_hour + 2) % 24, 3600, NightStyle::Hold);
    start();
    ASSERT_TRUE(waitFor([&] { return source() == picture.string(); }));
    const auto shown = seq();
    std::this_thread::sleep_for(1500ms);
    ASSERT_EQ(seq(), shown) << "held past the day interval";

    bus.publish<Topic::UPDATE_NIGHT_MODE>({false, local.tm_hour, (local.tm_hour + 2) % 24, 3600, NightStyle::Hold});
    ASSERT_TRUE(waitFor([&] { return seq() == shown + 1; }));
    EXPECT_EQ(panel().value("refresh", ""), "partial");
    EXPECT_EQ(shownBuffer(), PhotoRenderer::render(picture));
    EXPECT_TRUE(waitFor([&] { return seq() == shown + 2; }, 3000ms)) << "still held until the old night end";
    EXPECT_EQ(panel().value("refresh", ""), "full");
}
