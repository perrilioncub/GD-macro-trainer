// GDR2 Trainer - single-file Geode mod
// Target: GD 2.2081, Geode 5.3+, Windows

#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/async.hpp>
#include <gdr/gdr.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

using namespace geode::prelude;
using namespace cocos2d;

// ============================================================================
// GDR2 replay type - stock inputs, no custom extensions
// ============================================================================
struct TrainerReplay : gdr::Replay<TrainerReplay, gdr::Input<>> {
    TrainerReplay() : Replay("GDR2Trainer", 1) {}
};

// ============================================================================
// TimingTracker - stats math
// ============================================================================
struct ClickResult {
    int index;
    double deltaMs;
    bool inWindow;
};

class TimingTracker {
public:
    void reset() {
        m_total = 0; m_inWin = 0; m_streak = 0; m_best = 0;
        m_lastDelta = 0.0; m_recent.clear(); m_worst.clear();
        m_lastClickTime = -1.0; m_cps = 0.0;
    }

    void recordClick(double deltaMs, int windowMs, double timeSec) {
        m_total++;
        m_lastDelta = deltaMs;
        bool ok = std::abs(deltaMs) <= static_cast<double>(windowMs);
        if (ok) {
            m_inWin++; m_streak++;
            if (m_streak > m_best) m_best = m_streak;
        } else {
            m_streak = 0;
        }
        m_recent.push_back(deltaMs);
        if (m_recent.size() > 40) m_recent.pop_front();

        m_worst.push_back({ m_total, deltaMs, ok });
        std::sort(m_worst.begin(), m_worst.end(),
            [](auto const& a, auto const& b) {
                return std::abs(a.deltaMs) > std::abs(b.deltaMs);
            });
        if (m_worst.size() > 3) m_worst.resize(3);

        if (m_lastClickTime > 0.0) {
            double dt = timeSec - m_lastClickTime;
            if (dt > 0.0 && dt < 5.0) {
                double inst = 1.0 / dt;
                m_cps = m_cps * 0.7 + inst * 0.3;
            }
        }
        m_lastClickTime = timeSec;
    }

    void update(double timeSec) {
        if (m_lastClickTime > 0.0 && timeSec - m_lastClickTime > 0.5) {
            m_cps *= 0.97;
            if (m_cps < 0.1) m_cps = 0.0;
        }
    }

    int total() const { return m_total; }
    int inWin() const { return m_inWin; }
    double inWinPct() const {
        return m_total == 0 ? 0.0 : (100.0 * m_inWin / m_total);
    }
    int streak() const { return m_streak; }
    int best() const { return m_best; }
    double lastDelta() const { return m_lastDelta; }
    double cps() const { return m_cps; }
    std::vector<ClickResult> const& worst() const { return m_worst; }

    double calibratedLead() const {
        if (m_recent.empty()) return 0.0;
        double s = 0.0;
        for (auto d : m_recent) s += d;
        return s / static_cast<double>(m_recent.size());
    }
    double jitter() const {
        if (m_recent.size() < 2) return 0.0;
        double m = calibratedLead(), sq = 0.0;
        for (auto d : m_recent) { double x = d - m; sq += x * x; }
        return std::sqrt(sq / static_cast<double>(m_recent.size() - 1));
    }

private:
    int m_total = 0, m_inWin = 0, m_streak = 0, m_best = 0;
    double m_lastDelta = 0.0, m_cps = 0.0, m_lastClickTime = -1.0;
    std::deque<double> m_recent;
    std::vector<ClickResult> m_worst;
};

// ============================================================================
// Forward decls for cross-refs
// ============================================================================
class PreviewNode;
class StatsHud;

// ============================================================================
// MacroManager - global state singleton
// ============================================================================
class MacroManager {
public:
    static MacroManager& get() {
        static MacroManager instance;
        return instance;
    }

    Result<> loadFromFile(std::filesystem::path const& path) {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
            return Err("Could not open file");

        std::vector<std::uint8_t> bytes(
            (std::istreambuf_iterator<char>(file)),
            std::istreambuf_iterator<char>());
        file.close();

        log::info("Read {} bytes from {}", bytes.size(), path.filename().string());

        if (bytes.size() < 3 || bytes[0] != 'G' || bytes[1] != 'D' || bytes[2] != 'R')
            return Err("Not a valid GDR2 file");

        TrainerReplay replay;
        auto r = replay.importData(bytes);
        // libGDR result API: adapt this block if your version differs
        if (r.isErr()) return Err("GDR2 parse failed: {}", r.unwrapErr());

        // --- DIAGNOSTIC LOGGING -----------------------------------------
        log::info("--- GDR2 diagnostic ---");
        log::info("  raw inputs vector size: {}", replay.inputs.size());
        log::info("  duration: {:.2f}s", replay.duration);
        log::info("  framerate: {:.1f}Hz", replay.framerate);
        log::info("  gameVersion: {}", replay.gameVersion);
        log::info("  author: '{}'", replay.author);
        log::info("  description: '{}'", replay.description);
        log::info("  botInfo: name='{}' version={}",
            replay.botInfo.name, replay.botInfo.version);
        log::info("  ldm={} platformer={} seed={} coins={}",
            replay.ldm, replay.platformer, replay.seed, replay.coins);
        log::info("  deaths list size: {}", replay.deaths.size());
        if (!replay.inputs.empty()) {
            int n = std::min<size_t>(5, replay.inputs.size());
            for (int i = 0; i < n; ++i) {
                auto const& in = replay.inputs[i];
                log::info("  input[{}]: frame={} button={} p2={} down={}",
                    i, in.frame, (int)in.button, in.player2, in.down);
            }
        }
        log::info("--- end diagnostic ---");
        // -----------------------------------------------------------------

        m_p1.clear(); m_p2.clear();
        for (auto const& in : replay.inputs) {
            if (in.player2) m_p2.push_back(in);
            else            m_p1.push_back(in);
        }
        auto byFrame = [](auto const& a, auto const& b) { return a.frame < b.frame; };
        std::sort(m_p1.begin(), m_p1.end(), byFrame);
        std::sort(m_p2.begin(), m_p2.end(), byFrame);

        m_replay = std::move(replay);
        m_name = path.filename().string();
        m_timing.reset();

        log::info("Loaded GDR2 '{}': {} P1 + {} P2 inputs @ {:.1f}Hz",
            m_name, m_p1.size(), m_p2.size(), m_replay->framerate);

        Notification::create(fmt::format("Loaded {} ({} inputs)",
            m_name, m_p1.size() + m_p2.size()),
            NotificationIcon::Success, 2.0f)->show();
        return Ok();
    }

    void unload() {
        m_replay.reset(); m_p1.clear(); m_p2.clear(); m_name.clear();
        m_timing.reset();
        Notification::create("Macro unloaded", NotificationIcon::Info, 1.5f)->show();
    }

    bool isArmed() const { return m_replay.has_value(); }
    double framerate() const { return m_replay ? m_replay->framerate : 240.0; }
    std::string const& name() const { return m_name; }
    std::vector<gdr::Input<>> const& p1() const { return m_p1; }
    std::vector<gdr::Input<>> const& p2() const { return m_p2; }

    PlayLayer* pl() { return m_pl; }
    PreviewNode* preview() { return m_preview; }
    StatsHud* hud() { return m_hud; }
    TimingTracker& timing() { return m_timing; }

    void attach(PlayLayer* pl, PreviewNode* pv, StatsHud* hud) {
        m_pl = pl; m_preview = pv; m_hud = hud;
        m_frame = 0; m_timing.reset();
    }
    void detach() { m_pl = nullptr; m_preview = nullptr; m_hud = nullptr; }

    std::uint64_t frame() const { return m_frame; }
    void resetFrame() { m_frame = 0; }
    void advanceFrame() { ++m_frame; }

private:
    std::optional<TrainerReplay> m_replay;
    std::vector<gdr::Input<>> m_p1, m_p2;
    std::string m_name;
    PlayLayer* m_pl = nullptr;
    PreviewNode* m_preview = nullptr;
    StatsHud* m_hud = nullptr;
    TimingTracker m_timing;
    std::uint64_t m_frame = 0;
};

// ============================================================================
// PreviewNode - world-space click markers
// ============================================================================
struct MarkerSeg {
    std::uint64_t pressFrame;
    std::uint64_t releaseFrame;
    int button;
};

static std::vector<MarkerSeg> pairInputs(
    std::vector<gdr::Input<>> const& inputs,
    std::uint64_t currentFrame, std::uint64_t lookaheadFrames)
{
    std::vector<MarkerSeg> out;
    std::uint64_t const windowEnd = currentFrame + lookaheadFrames;
    std::array<std::int64_t, 4> open = { -1, -1, -1, -1 };

    for (auto const& in : inputs) {
        if (in.button < 1 || in.button > 3) continue;
        if (in.down) {
            open[in.button] = static_cast<std::int64_t>(in.frame);
        } else if (open[in.button] >= 0) {
            auto p = static_cast<std::uint64_t>(open[in.button]);
            auto r = in.frame;
            open[in.button] = -1;
            if (r >= currentFrame && p <= windowEnd)
                out.push_back({ p, r, in.button });
        }
        if (in.frame > windowEnd) break;
    }
    for (int b = 1; b <= 3; ++b) {
        if (open[b] >= 0) {
            auto p = static_cast<std::uint64_t>(open[b]);
            if (p >= currentFrame && p <= windowEnd)
                out.push_back({ p, p, b });
        }
    }
    return out;
}

static void drawSegs(CCDrawNode* draw, std::vector<MarkerSeg> const& segs,
                     float ax, float ay, std::uint64_t curFrame,
                     float xVel, double fr, float halfH,
                     ccColor4F pressCol, ccColor4F holdCol)
{
    for (auto const& s : segs) {
        double dtP = (static_cast<double>(s.pressFrame)   - curFrame) / fr;
        double dtR = (static_cast<double>(s.releaseFrame) - curFrame) / fr;
        float x1 = ax + xVel * static_cast<float>(dtP);
        float x2 = ax + xVel * static_cast<float>(dtR);
        if (x2 < x1) std::swap(x1, x2);
        if (std::abs(x2 - x1) < 3.0f) {
            draw->drawSegment(ccp(x1, ay - halfH), ccp(x1, ay + halfH),
                              2.0f, pressCol);
        } else {
            CCPoint v[4] = {
                ccp(x1, ay - halfH), ccp(x2, ay - halfH),
                ccp(x2, ay + halfH), ccp(x1, ay + halfH),
            };
            ccColor4F fill = holdCol; fill.a = 0.30f;
            draw->drawPolygon(v, 4, fill, 1.5f, holdCol);
        }
    }
}

class PreviewNode : public CCNode {
public:
    static PreviewNode* create() {
        auto ret = new (std::nothrow) PreviewNode();
        if (ret && ret->init()) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }

    bool init() override {
        if (!CCNode::init()) return false;
        m_draw = CCDrawNode::create();
        m_draw->setZOrder(1000);
        this->addChild(m_draw);
        return true;
    }

    void redraw(PlayLayer* pl, std::uint64_t curFrame, float xVel, double fr) {
        m_draw->clear();
        if (!pl) return;
        auto& mgr = MacroManager::get();
        if (!mgr.isArmed()) return;

        double lookaheadSec = Mod::get()->getSettingValue<double>("lookahead");
        auto lookF = static_cast<std::uint64_t>(lookaheadSec * fr);
        float halfH = static_cast<float>(
            Mod::get()->getSettingValue<double>("marker-height")) * 0.5f;

        if (pl->m_player1) {
            auto segs = pairInputs(mgr.p1(), curFrame, lookF);
            drawSegs(m_draw, segs,
                pl->m_player1->getPositionX(), pl->m_player1->getPositionY(),
                curFrame, xVel, fr, halfH,
                ccColor4F{ 1.0f, 1.0f, 1.0f, 0.9f },
                ccColor4F{ 0.15f, 1.0f, 0.5f, 1.0f });
        }
        if (Mod::get()->getSettingValue<bool>("show-p2") &&
            pl->m_player2 && pl->m_player2->isVisible())
        {
            auto segs = pairInputs(mgr.p2(), curFrame, lookF);
            drawSegs(m_draw, segs,
                pl->m_player2->getPositionX(), pl->m_player2->getPositionY(),
                curFrame, xVel, fr, halfH,
                ccColor4F{ 0.5f, 0.85f, 1.0f, 0.9f },
                ccColor4F{ 1.0f, 0.65f, 0.2f, 1.0f });
        }
    }

    void spawnFeedback(CCPoint const& pos, double deltaMs, bool inWin) {
        if (!Mod::get()->getSettingValue<bool>("show-feedback")) return;
        std::string t = fmt::format("{}{}", deltaMs >= 0 ? "+" : "",
                                    static_cast<int>(std::round(deltaMs)));
        auto l = CCLabelBMFont::create(t.c_str(), "bigFont.fnt");
        if (!l) return;
        l->setPosition(pos + ccp(0.f, 30.f));
        l->setScale(0.45f);
        if (inWin) l->setColor({ 100, 255, 140 });
        else       l->setColor({ 255, 110, 110 });
        this->addChild(l);
        l->runAction(CCSequence::create(
            CCSpawn::create(
                CCMoveBy::create(0.9f, ccp(0.f, 45.f)),
                CCFadeOut::create(0.9f), nullptr),
            CCRemoveSelf::create(), nullptr));
    }

private:
    CCDrawNode* m_draw = nullptr;
};

// ============================================================================
// StatsHud - top-left overlay
// ============================================================================
class StatsHud : public CCNode {
public:
    static StatsHud* create() {
        auto ret = new (std::nothrow) StatsHud();
        if (ret && ret->init()) { ret->autorelease(); return ret; }
        delete ret;
        return nullptr;
    }

    bool init() override {
        if (!CCNode::init()) return false;
        auto win = CCDirector::sharedDirector()->getWinSize();
        this->setContentSize({ 260.f, 130.f });
        this->setAnchorPoint({ 0.f, 1.f });
        this->setPosition({ 6.f, win.height - 6.f });
        this->setZOrder(9000);

        float y = 118.f;
        m_title = mkLabel(y, 0.40f); y -= 18.f;
        m_iw    = mkLabel(y);        y -= 15.f;
        m_cps   = mkLabel(y);        y -= 15.f;
        m_stk   = mkLabel(y);        y -= 15.f;
        m_last  = mkLabel(y);        y -= 15.f;
        m_worst = mkLabel(y);        y -= 15.f;
        m_calib = mkLabel(y);
        for (auto* l : { m_title, m_iw, m_cps, m_stk, m_last, m_worst, m_calib })
            this->addChild(l);
        m_title->setString("GDR2 Trainer");
        return true;
    }

    void refresh(TimingTracker const& t) {
        m_iw->setString(fmt::format("In-window {:.0f}% ({}/{})",
            t.inWinPct(), t.inWin(), t.total()).c_str());
        m_cps->setString(fmt::format("{:.1f} CPS", t.cps()).c_str());
        m_stk->setString(fmt::format("Streak {} (best {})",
            t.streak(), t.best()).c_str());
        if (t.total() > 0) {
            m_last->setString(fmt::format("Last {}{:.0f}ms",
                t.lastDelta() >= 0 ? "+" : "", t.lastDelta()).c_str());
        } else {
            m_last->setString("Last -");
        }
        std::string w = "Worst:";
        for (auto const& c : t.worst())
            w += fmt::format(" #{}({}{:.0f})",
                c.index, c.deltaMs >= 0 ? "+" : "", c.deltaMs);
        m_worst->setString(w.c_str());
        m_calib->setString(fmt::format(
            "Calibrated lead {:.0f}ms  jitter {:.0f}ms",
            t.calibratedLead(), t.jitter()).c_str());
    }

private:
    CCLabelBMFont* m_title = nullptr;
    CCLabelBMFont* m_iw = nullptr;
    CCLabelBMFont* m_cps = nullptr;
    CCLabelBMFont* m_stk = nullptr;
    CCLabelBMFont* m_last = nullptr;
    CCLabelBMFont* m_worst = nullptr;
    CCLabelBMFont* m_calib = nullptr;

    static CCLabelBMFont* mkLabel(float y, float sc = 0.35f) {
        auto l = CCLabelBMFont::create("", "chatFont.fnt");
        l->setAnchorPoint({ 0.f, 0.5f });
        l->setPosition({ 8.f, y });
        l->setScale(sc);
        return l;
    }
};

// ============================================================================
// PlayLayer hook - lifecycle, frame count, UI attach, progress restore
// ============================================================================
struct GDR2PlayLayerHook : geode::Modify<GDR2PlayLayerHook, PlayLayer> {
    struct Fields {
        bool snapped = false;
        int savedAttempts = 0, savedJumps = 0;
        int savedNormalPct = 0, savedPracticePct = 0;
        PreviewNode* preview = nullptr;
        StatsHud* hud = nullptr;
        float lastPX = 0.f, xVel = 0.f;
        std::uint64_t lastFrame = 0;
        int hudTick = 0;
    };

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;
        auto& mgr = MacroManager::get();
        if (!mgr.isArmed()) return true;

        m_fields->savedAttempts    = level->m_attempts;
        m_fields->savedJumps       = level->m_jumps;
        m_fields->savedNormalPct   = level->m_normalPercent;
        m_fields->savedPracticePct = level->m_practicePercent;
        m_fields->snapped = true;

        auto preview = PreviewNode::create();
        if (preview && this->m_objectLayer) {
            this->m_objectLayer->addChild(preview, 1000);
            m_fields->preview = preview;
        }
        if (Mod::get()->getSettingValue<bool>("show-stats")) {
            auto hud = StatsHud::create();
            if (hud) { this->addChild(hud, 9000); m_fields->hud = hud; }
        }
        auto banner = CCLabelBMFont::create(
            "PRACTICE - PROGRESS DISABLED", "bigFont.fnt");
        if (banner) {
            auto win = CCDirector::sharedDirector()->getWinSize();
            banner->setPosition({ win.width / 2.f, 18.f });
            banner->setScale(0.35f);
            banner->setColor({ 255, 180, 60 });
            banner->setOpacity(200);
            this->addChild(banner, 9000);
        }
        mgr.attach(this, m_fields->preview, m_fields->hud);
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        auto& mgr = MacroManager::get();
        mgr.resetFrame();
        m_fields->lastFrame = 0;
        m_fields->xVel = 0.f;
        m_fields->lastPX = this->m_player1 ? this->m_player1->getPositionX() : 0.f;
        if (m_fields->snapped) mgr.timing().reset();
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        PlayLayer::processCommands(dt, isHalfTick, isLastTick);
        // Advance frame only on full-tick calls so we stay in sync with GDR2's
        // 240Hz frame numbering (half-ticks are physics substeps).
        if (m_fields->snapped && !isHalfTick)
            MacroManager::get().advanceFrame();
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        if (!m_fields->snapped) return;
        auto& mgr = MacroManager::get();
        double fr = mgr.framerate();
        auto cur = mgr.frame();

        if (this->m_player1) {
            float px = this->m_player1->getPositionX();
            if (cur > m_fields->lastFrame) {
                double dts = static_cast<double>(cur - m_fields->lastFrame) / fr;
                if (dts > 0.0)
                    m_fields->xVel = static_cast<float>((px - m_fields->lastPX) / dts);
            }
            m_fields->lastPX = px;
            m_fields->lastFrame = cur;
        }

        if (m_fields->preview)
            m_fields->preview->redraw(this, cur, m_fields->xVel, fr);

        auto& t = mgr.timing();
        double lt = static_cast<double>(cur) / fr;
        t.update(lt);
        if (m_fields->hud && ++m_fields->hudTick >= 24) {
            m_fields->hudTick = 0;
            m_fields->hud->refresh(t);
        }
    }

    void levelComplete() {
        if (m_fields->snapped) {
            log::info("levelComplete suppressed (trainer armed)");
            return;
        }
        PlayLayer::levelComplete();
    }

    void onQuit() {
        if (m_fields->snapped && m_level) {
            m_level->m_attempts        = m_fields->savedAttempts;
            m_level->m_jumps           = m_fields->savedJumps;
            m_level->m_normalPercent   = m_fields->savedNormalPct;
            m_level->m_practicePercent = m_fields->savedPracticePct;
            MacroManager::get().detach();
        }
        PlayLayer::onQuit();
    }
};

// ============================================================================
// GJBaseGameLayer::handleButton hook - capture user clicks
// ============================================================================
static gdr::Input<> const* nearestInput(
    std::vector<gdr::Input<>> const& list,
    std::uint64_t frame, int button, bool wantDown)
{
    gdr::Input<> const* best = nullptr;
    std::int64_t bestDist = std::numeric_limits<std::int64_t>::max();
    for (auto const& in : list) {
        if (in.button != button) continue;
        if (in.down != wantDown) continue;
        std::int64_t d = std::llabs(static_cast<std::int64_t>(in.frame) -
                                    static_cast<std::int64_t>(frame));
        if (d < bestDist) { bestDist = d; best = &in; }
    }
    return best;
}

struct GDR2BaseHook : geode::Modify<GDR2BaseHook, GJBaseGameLayer> {
    void handleButton(bool down, int button, bool p1) {
        GJBaseGameLayer::handleButton(down, button, p1);

        auto& mgr = MacroManager::get();
        if (!mgr.isArmed()) return;
        auto* pl = mgr.pl();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) return;
        if (!down) return;

        auto cur = mgr.frame();
        auto const& list = p1 ? mgr.p1() : mgr.p2();
        auto const* match = nearestInput(list, cur, button, true);
        if (!match) return;

        double fr = mgr.framerate();
        double deltaMs = (static_cast<double>(cur) -
                          static_cast<double>(match->frame)) * (1000.0 / fr);
        int winMs = static_cast<int>(
            Mod::get()->getSettingValue<std::int64_t>("in-window-ms"));
        double lt = static_cast<double>(cur) / fr;
        mgr.timing().recordClick(deltaMs, winMs, lt);

        if (mgr.preview()) {
            auto* player = p1 ? pl->m_player1 : pl->m_player2;
            if (player) {
                bool ok = std::abs(deltaMs) <= winMs;
                mgr.preview()->spawnFeedback(player->getPosition(), deltaMs, ok);
            }
        }
    }
};

// ============================================================================
// PauseLayer hook - Load / Unload button
// ============================================================================
class $modify(GDR2PauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto& mgr = MacroManager::get();
        bool armed = mgr.isArmed();

        auto sprite = ButtonSprite::create(
            armed ? "Unload GDR2" : "Load GDR2",
            "bigFont.fnt", "GJ_button_05.png", 0.6f);
        if (!sprite) return;
        sprite->setScale(0.55f);

        auto btn = CCMenuItemSpriteExtra::create(
            sprite, this,
            menu_selector(GDR2PauseLayer::onGdr2Button));

        auto center = this->getChildByIDRecursive("center-button-menu");
        if (auto menu = dynamic_cast<CCMenu*>(center)) {
            menu->addChild(btn);
            menu->updateLayout();
        } else {
            auto m = CCMenu::create();
            auto win = CCDirector::sharedDirector()->getWinSize();
            m->setPosition({ 60.f, win.height - 30.f });
            m->addChild(btn);
            this->addChild(m, 100);
        }

        if (armed) {
            auto lbl = CCLabelBMFont::create(
                fmt::format("Loaded: {}", mgr.name()).c_str(), "chatFont.fnt");
            auto win = CCDirector::sharedDirector()->getWinSize();
            lbl->setPosition({ win.width / 2.f, 8.f });
            lbl->setScale(0.4f);
            lbl->setColor({ 180, 255, 180 });
            this->addChild(lbl, 100);
        }
    }

    void onGdr2Button(CCObject*) {
        auto& mgr = MacroManager::get();
        if (mgr.isArmed()) {
            mgr.unload();
            Notification::create("Close and reopen pause menu",
                NotificationIcon::Info, 2.f)->show();
            return;
        }
        file::FilePickOptions opts;
        file::FilePickOptions::Filter filter;
        filter.description = "GDR2 Replays";
        filter.files = { "*.gdr2" };
        opts.filters = { filter };

        // Geode v5 API: async::spawn instead of .listen. The callback receives
        // Result<optional<path>> by value; optional is empty if the user cancelled.
        async::spawn(
            file::pick(file::PickMode::OpenFile, opts),
            [](Result<std::optional<std::filesystem::path>> result) {
                if (result.isErr()) return;
                auto opt = result.unwrap();
                if (!opt.has_value()) return; // user cancelled
                auto r = MacroManager::get().loadFromFile(opt.value());
                if (r.isErr()) {
                    Notification::create(
                        fmt::format("Load failed: {}", r.unwrapErr()),
                        NotificationIcon::Error, 3.f)->show();
                }
            }
        );
    }
};

// ============================================================================
// Entry
// ============================================================================
$execute {
    log::info("GDR2 Trainer loaded (GD 2.2081 / Geode 5.3+)");
    (void)MacroManager::get();
}
