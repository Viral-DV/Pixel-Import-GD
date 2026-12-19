#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/async.hpp>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <string>

using namespace geode::prelude;

static void alertMsg(std::string const& text) {
    FLAlertLayer::create("Pixel Import", text.c_str(), "OK")->show();
}

static void setChannelColor(GJEffectManager* em, int id, ccColor3B color) {
    if (!em) return;
    auto act = ColorAction::create(color, false, 0);
    act->m_colorID = id;
    em->setColorAction(act, id);
}

static void importImage(std::filesystem::path const& path) {
    auto lel = LevelEditorLayer::get();
    if (!lel) return;

    auto mod = Mod::get();
    int objID    = (int)mod->getSettingValue<int64_t>("object-id");
    float pxSize = (float)mod->getSettingValue<double>("pixel-size");
    int startCh  = (int)mod->getSettingValue<int64_t>("start-channel");
    int maxCol   = (int)mod->getSettingValue<int64_t>("max-colors");
    int maxDim   = (int)mod->getSettingValue<int64_t>("max-dimension");
    maxCol = std::min(maxCol, 999 - startCh + 1);

    auto read = file::readBinary(path);
    if (!read) return alertMsg("Can't read the file.");
    auto bytes = read.unwrap();

    auto img = new CCImage();
    if (!img->initWithImageData(bytes.data(), (int)bytes.size())) {
        img->release();
        return alertMsg("Can't decode the image (use PNG/JPG).");
    }
    int w = img->getWidth(), h = img->getHeight();
    if (w > maxDim || h > maxDim) {
        img->release();
        return alertMsg("Image is too big. Raise 'Max image side' in mod settings or resize it.");
    }
    unsigned char* d = img->getData();
    int bpp = img->hasAlpha() ? 4 : 3;

    // 1. Reduce colors until the palette fits into the available channels
    std::unordered_map<uint32_t, int> palMap;
    int shift = 0;
    for (; shift <= 7; ++shift) {
        palMap.clear();
        for (int i = 0; i < w * h; ++i) {
            unsigned char* p = d + i * bpp;
            if (bpp == 4 && p[3] < 128) continue;
            uint32_t key = ((p[0] >> shift) << 16) | ((p[1] >> shift) << 8) | (p[2] >> shift);
            palMap.emplace(key, 0);
        }
        if ((int)palMap.size() <= maxCol) break;
    }

    std::vector<ccColor3B> palette;
    for (auto& [key, idx] : palMap) {
        idx = (int)palette.size();
        int half = shift ? (1 << (shift - 1)) : 0;
        palette.push_back({
            (GLubyte)std::min(255, (int)(((key >> 16) & 0xFF) << shift) + half),
            (GLubyte)std::min(255, (int)(((key >> 8) & 0xFF) << shift) + half),
            (GLubyte)std::min(255, (int)((key & 0xFF) << shift) + half)
        });
    }

    std::vector<int> cell(w * h, -1);
    for (int i = 0; i < w * h; ++i) {
        unsigned char* p = d + i * bpp;
        if (bpp == 4 && p[3] < 128) continue;
        uint32_t key = ((p[0] >> shift) << 16) | ((p[1] >> shift) << 8) | (p[2] >> shift);
        cell[i] = palMap[key];
    }
    img->release();

    // 2. Allocate color channels: continue after channels already used by objects in the level,
    //    and reuse a channel when an identical color already exists in our range
    GJEffectManager* em1 = lel->m_effectManager;
    GJEffectManager* em2 = lel->m_levelSettings ? lel->m_levelSettings->m_effectManager : nullptr;

    int maxUsed = startCh - 1;
    if (lel->m_objects) {
        for (auto obj : CCArrayExt<GameObject*>(lel->m_objects)) {
            if (obj->m_baseColor) {
                int id = obj->m_baseColor->m_colorID;
                if (id >= startCh && id < 1000) maxUsed = std::max(maxUsed, id);
            }
            if (obj->m_detailColor) {
                int id = obj->m_detailColor->m_colorID;
                if (id >= startCh && id < 1000) maxUsed = std::max(maxUsed, id);
            }
        }
    }

    std::unordered_map<uint32_t, int> existing;
    if (em1) {
        for (int chn = startCh; chn <= maxUsed; ++chn) {
            if (auto act = em1->getColorAction(chn)) {
                auto c = act->m_color;
                existing[((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b] = chn;
            }
        }
    }

    std::vector<int> chanOf(palette.size(), 0);
    std::vector<bool> isNew(palette.size(), false);
    int nextFree = maxUsed + 1;
    for (size_t i = 0; i < palette.size(); ++i) {
        uint32_t key = ((uint32_t)palette[i].r << 16) | ((uint32_t)palette[i].g << 8) | palette[i].b;
        auto it = existing.find(key);
        if (it != existing.end()) {
            chanOf[i] = it->second;
        } else {
            chanOf[i] = nextFree++;
            isNew[i] = true;
        }
    }
    if (nextFree - 1 > 999) {
        return alertMsg("Not enough free color channels (max 999). Use fewer colors or a lower 'First color channel'.");
    }
    for (size_t i = 0; i < palette.size(); ++i) {
        if (!isNew[i]) continue;
        setChannelColor(em1, chanOf[i], palette[i]);
        if (em2 && em2 != em1) setChannelColor(em2, chanOf[i], palette[i]);
    }

    // 3. Place blocks (merge horizontal runs of the same color)
    auto center = lel->m_objectLayer->convertToNodeSpace(CCDirector::get()->getWinSize() / 2);
    float ox = center.x - (w * pxSize) / 2.f;
    float oy = center.y - (h * pxSize) / 2.f;
    float sy = pxSize / 30.f;

    auto created = CCArray::create();
    int count = 0;
    for (int y = 0; y < h; ++y) {
        int x = 0;
        while (x < w) {
            int c = cell[y * w + x];
            if (c < 0) { ++x; continue; }
            int run = 1;
            while (x + run < w && cell[y * w + x + run] == c) ++run;

            CCPoint pos(ox + (x + (run - 1) / 2.f) * pxSize, oy + (h - 1 - y) * pxSize);
            if (auto obj = lel->createObject(objID, pos, true)) {
                obj->updateCustomScaleX(run * pxSize / 30.f);
                obj->updateCustomScaleY(sy);
                int ch = chanOf[c];
                if (obj->m_baseColor) obj->m_baseColor->m_colorID = ch;
                if (obj->m_detailColor) obj->m_detailColor->m_colorID = ch;
                created->addObject(obj);
                ++count;
            }
            x += run;
        }
    }
    lel->updateObjectColors(created);

    alertMsg(fmt::format("Done: {} objects, {} colors.", count, palette.size()));
}

class $modify(PixelImportPause, EditorPauseLayer) {
    bool init(LevelEditorLayer* lel) {
        if (!EditorPauseLayer::init(lel)) return false;

        auto spr = ButtonSprite::create("Pixel Import");
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(PixelImportPause::onPixelImport));
        auto menu = CCMenu::create();
        menu->setID("pixel-import-menu"_spr);
        menu->addChild(btn);
        auto ws = CCDirector::get()->getWinSize();
        menu->setPosition(ws.width - 70.f, ws.height - 25.f);
        this->addChild(menu);
        return true;
    }

    void onPixelImport(CCObject*) {
        file::FilePickOptions opts;
        opts.filters = {{"Images", {"*.png", "*.jpg", "*.jpeg"}}};
        async::spawn(
            file::pick(file::PickMode::OpenFile, opts),
            [](Result<std::optional<std::filesystem::path>> result) {
                if (!result.isOk()) return;
                auto opt = result.unwrap();
                if (!opt) return; // user cancelled
                importImage(*opt);
            }
        );
    }
};
