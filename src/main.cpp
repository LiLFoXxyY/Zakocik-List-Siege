#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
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
    asp::fs::Path outputPath() {
#ifdef GEODE_IS_WINDOWS
        if (auto home = _wgetenv(L"USERPROFILE")) {
            auto docs = std::filesystem::path(home) / L"Documents";
            std::error_code ec;
            if (std::filesystem::exists(docs, ec)) {
                auto file = (docs / L"zakoncik-progress.json").wstring();
                return asp::fs::Path(geode::utils::string::wideToUtf8(file));
            }
        }
#endif
        return Mod::get()->getSaveDir() / "zakoncik-progress.json";
    }

    matjson::Value load() {
        auto data = Mod::get()->getSavedValue<matjson::Value>("data", matjson::Value::object());
        if (!data.contains("levels")) data["levels"] = matjson::Value::object();
        return data;
    }

    void store(matjson::Value data) {
        data["zakoncik"] = 1;
        data["player"] = Mod::get()->getSettingValue<std::string>("player");
        Mod::get()->setSavedValue("data", data);
        auto res = file::writeStringSafe(outputPath(), data.dump());
        if (!res) log::warn("Could not write progress file");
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

    // from 0: updates "best". From a start position: updates "run" (longest one wins).
    void record(GJGameLevel* level, int from, int to) {
        int id = level->m_levelID.value();
        if (id <= 0 || to <= from) return;
        auto data = load();
        auto key = std::to_string(id);
        if (!data["levels"].contains(key)) {
            auto entry = matjson::Value::object();
            entry["name"] = std::string(level->m_levelName);
            entry["best"] = 0;
            entry["run"] = "";
            entry["runLength"] = 0;
            entry["place"] = 0;
            data["levels"][key] = entry;
        }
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
        if (needPlace) fetchPlace(id);
    }
}

class $modify(SiegePlayLayer, PlayLayer) {
    struct Fields {
        int m_from = 0;
    };

    bool tracked() {
        return m_level && m_level->m_stars.value() >= 10 && !m_isPlatformer && !m_isPracticeMode;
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
        if (count && m_player1->m_isDead) record(m_level, m_fields->m_from, percent);
    }

    void levelComplete() {
        if (tracked()) record(m_level, m_fields->m_from, 100);
        PlayLayer::levelComplete();
    }
};
