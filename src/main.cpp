#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/file.hpp>
#include <filesystem>
#include <cstdlib>
#include <ctime>

using namespace geode::prelude;

namespace {
    // Windows: Documents (the browser is not allowed to open files inside AppData).
    // Android: the mod's save folder.
    asp::fs::Path outputPath(std::string const& name) {
#ifdef GEODE_IS_WINDOWS
        if (auto home = _wgetenv(L"USERPROFILE")) {
            auto docs = std::filesystem::path(home) / L"Documents";
            std::error_code ec;
            if (std::filesystem::exists(docs, ec)) {
                auto folder = geode::utils::string::wideToUtf8(docs.wstring());
                return asp::fs::Path(folder) / name;
            }
        }
#endif
        return Mod::get()->getSaveDir() / name;
    }

    matjson::Value load() {
        auto data = Mod::get()->getSavedValue<matjson::Value>("data", matjson::Value::object());
        if (!data.contains("levels")) data["levels"] = matjson::Value::object();
        return data;
    }

    // Sends everything to the online list; a lost request is covered by the next one.
    void upload(matjson::Value const& data) {
        auto server = Mod::get()->getSettingValue<std::string>("server");
        auto key = Mod::get()->getSettingValue<std::string>("key");
        if (server.empty() || key.empty()) return;
        while (!server.empty() && server.back() == '/') server.pop_back();
        static async::TaskHolder<web::WebResponse> holder;
        holder.spawn(
            web::WebRequest().header("x-key", key).bodyJSON(data).post(server + "/api/progress"),
            [](web::WebResponse res) {
                if (!res.ok()) log::warn("Upload failed with status {}", res.code());
            }
        );
    }

    void store(matjson::Value data) {
        data["zakoncik"] = 1;
        data["player"] = Mod::get()->getSettingValue<std::string>("player");
        Mod::get()->setSavedValue("data", data);
        upload(data);
        auto json = data.dump();
        auto res = file::writeStringSafe(outputPath("zakoncik-progress.json"), json);
        if (!res) log::warn("Could not write progress file");
        // the site loads this one by itself when it sits in the same folder
        auto live = file::writeStringSafe(outputPath("zakoncik-live.js"), "window.ZAKONCIK_LIVE=" + json + ";");
        if (!live) log::warn("Could not write live file");
    }

    void fetchPlace(int id) {
        static async::TaskHolder<web::WebResponse> holder;
        holder.spawn(
            web::WebRequest().get(fmt::format("https://gdladder.com/api/levels/{}", id)),
            [id](web::WebResponse res) {
                if (!res.ok()) return;
                auto json = res.json();
                if (!json) return;
                auto body = json.unwrap();
                if (!body.contains("DifficultyIndex")) return;
                int place = static_cast<int>(body["DifficultyIndex"].asInt().unwrapOr(0));
                if (place <= 0) return;
                auto data = load();
                auto key = std::to_string(id);
                if (!data["levels"].contains(key)) return;
                data["levels"][key]["place"] = place;
                store(data);
            }
        );
    }

    // Local copies have no online ID, so they are recognised by name and original.
    std::string copyKey(GJGameLevel* level) {
        int id = level->m_levelID.value();
        if (id > 0) return std::to_string(id);
        return fmt::format("local:{}:{}", std::string(level->m_levelName), level->m_originalLevel.value());
    }

    bool isActive(matjson::Value& data, std::string const& key) {
        return data["levels"].contains(key) && data["levels"][key]["active"].asBool().unwrapOr(true);
    }

    struct Siege {
        std::string key; // empty = this level is not under siege
        bool copy = false;
    };

    Siege siegeFor(GJGameLevel* level) {
        if (!level) return {};
        auto data = load();
        auto own = copyKey(level);
        if (isActive(data, own)) return { own, false };
        if (data.contains("copies") && data["copies"].contains(own)) {
            auto target = data["copies"][own].asString().unwrapOr("");
            if (!target.empty() && isActive(data, target)) return { target, true };
        }
        return {};
    }

    // from 0: updates "best". From a start position: updates "run" (longest one wins).
    void record(std::string const& key, int from, int to) {
        if (to <= from) return;
        auto data = load();
        if (!isActive(data, key)) return;
        auto& entry = data["levels"][key];
        if (from <= 0) {
            if (to <= entry["best"].asInt().unwrapOr(0)) return;
            entry["best"] = to;
        } else {
            if (to - from <= entry["runLength"].asInt().unwrapOr(0)) return;
            entry["runLength"] = to - from;
            entry["run"] = fmt::format("{}-{}", from, to);
        }
        entry["updatedAt"] = static_cast<int>(std::time(nullptr));
        bool needPlace = entry["place"].asInt().unwrapOr(0) <= 0;
        store(data);
        if (needPlace) fetchPlace(std::atoi(key.c_str()));
    }

    void startSiege(GJGameLevel* level) {
        int id = level->m_levelID.value();
        if (id <= 0) return;
        auto data = load();
        auto key = std::to_string(id);
        if (!data["levels"].contains(key)) {
            auto entry = matjson::Value::object();
            entry["name"] = std::string(level->m_levelName);
            entry["best"] = level->m_normalPercent.value(); // your current record in the game
            entry["run"] = "";
            entry["runLength"] = 0;
            entry["place"] = 0;
            data["levels"][key] = entry;
        }
        data["levels"][key]["active"] = true;
        data["levels"][key]["updatedAt"] = static_cast<int>(std::time(nullptr));
        store(data);
        fetchPlace(id);
        Notification::create("Siege started!", NotificationIcon::Success)->show();
    }

    void stopSiege(std::string const& key) {
        auto data = load();
        if (!data["levels"].contains(key)) return;
        data["levels"][key]["active"] = false;
        store(data);
        Notification::create("Siege stopped", NotificationIcon::Info)->show();
    }

    // Asks which siege a startpos copy belongs to: best guess first, "Next" for the others.
    void askLink(std::string copy, std::vector<std::pair<std::string, std::string>> options, size_t index) {
        auto option = options[index % options.size()];
        std::string key = option.first;
        std::string name = option.second;
        createQuickPopup(
            "StartPos copy",
            fmt::format("Add this copy to the siege on <cy>{}</c>?", name),
            "Next", "Yes",
            [copy, key, options, index](auto, bool yes) {
                if (!yes) {
                    if (options.size() > 1) askLink(copy, options, index + 1);
                    return;
                }
                auto data = load();
                if (!data.contains("copies")) data["copies"] = matjson::Value::object();
                data["copies"][copy] = key;
                store(data);
                Notification::create("Copy added to the siege", NotificationIcon::Success)->show();
            }
        );
    }
}

class $modify(SiegePlayLayer, PlayLayer) {
    struct Fields {
        int m_from = 0;
    };

    bool tracked() {
        return !m_isPlatformer && !m_isPracticeMode && !siegeFor(m_level).key.empty();
    }

    void saveRun(int percent) {
        auto siege = siegeFor(m_level);
        // a copy can be edited, so it only counts for runs from a start position
        if (siege.key.empty() || (siege.copy && m_fields->m_from <= 0)) return;
        record(siege.key, m_fields->m_from, percent);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        m_fields->m_from = m_isTestMode ? this->getCurrentPercentInt() : 0;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        bool count = object != m_anticheatSpike && tracked() && m_player1 && !m_player1->m_isDead;
        int percent = count ? this->getCurrentPercentInt() : 0;
        PlayLayer::destroyPlayer(player, object);
        // noclip does not set m_isDead, so it is not counted
        if (count && m_player1->m_isDead) this->saveRun(percent);
    }

    void levelComplete() {
        if (tracked()) this->saveRun(100);
        PlayLayer::levelComplete();
    }
};

class $modify(SiegePauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto play = PlayLayer::get();
        if (!play || !play->m_level || play->m_isPlatformer) return;
        auto level = play->m_level;
        auto siege = siegeFor(level);
        auto size = CCDirector::get()->getWinSize();

        // stacked in the top left corner, away from the level name
        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });
        float y = size.height - 20.f;
        auto add = [&](char const* text, cocos2d::SEL_MenuHandler handler) {
            auto sprite = ButtonSprite::create(text);
            sprite->setScale(.5f);
            auto button = CCMenuItemSpriteExtra::create(sprite, this, handler);
            button->setPosition({ 75.f, y });
            y -= 24.f;
            menu->addChild(button);
        };

        if (!siege.key.empty()) {
            add(siege.copy ? "Copy in Siege" : "Stop Siege", menu_selector(SiegePauseLayer::onStop));
        } else {
            int id = level->m_levelID.value();
            if (id > 0) add("Start Siege", menu_selector(SiegePauseLayer::onStart));
            // rated demons are originals, everything else may be a startpos copy
            if (id <= 0 || level->m_stars.value() < 10) {
                add("Add StartPos copy", menu_selector(SiegePauseLayer::onCopy));
            }
        }
        this->addChild(menu, 100);
    }

    void note(char const* text) {
        Notification::create(text, NotificationIcon::Info)->show();
    }

    void onStart(CCObject*) {
        auto play = PlayLayer::get();
        if (!play) return;
        if (play->m_level->m_normalPercent.value() >= 100) return this->note("You already beat this level");
        startSiege(play->m_level);
    }

    void onStop(CCObject*) {
        auto play = PlayLayer::get();
        if (!play) return;
        auto siege = siegeFor(play->m_level);
        if (siege.copy) return this->note("This copy already counts for the siege");
        if (!siege.key.empty()) stopSiege(siege.key);
    }

    void onCopy(CCObject*) {
        auto play = PlayLayer::get();
        if (!play) return;
        auto level = play->m_level;
        auto data = load();
        std::vector<std::pair<std::string, std::string>> options;
        auto original = std::to_string(level->m_originalLevel.value());
        auto name = std::string(level->m_levelName);
        for (auto& [key, entry] : data["levels"]) {
            if (!entry["active"].asBool().unwrapOr(true)) continue;
            auto title = entry["name"].asString().unwrapOr(key);
            std::pair<std::string, std::string> option { key, title };
            // the original of the copy, or a matching name, is offered first
            if (key == original || name.find(title) != std::string::npos) options.insert(options.begin(), option);
            else options.push_back(option);
        }
        if (options.empty()) return this->note("Start a siege on the original level first");
        askLink(copyKey(level), options, 0);
    }
};
