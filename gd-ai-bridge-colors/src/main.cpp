// Editor Go To, by Kipiszke.
// Adds a "Go To" button to the editor's pause menu (Esc). It opens a small popup where you type an X and a Y,
// and the editor camera jumps there.
#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/Notification.hpp>

#include "Util.hpp"

using namespace geode::prelude;

namespace {
    constexpr float GROUND_OFFSET = 90.f;  // the level's y=0 sits this far above the object layer's origin
    constexpr float BLOCK = 30.f;          // units per block

    struct Camera {
        float x, y;
    };

    // The level point at the center of the screen.
    Camera readCamera(LevelEditorLayer* lel) {
        auto layer = lel->m_objectLayer;
        auto size = CCDirector::get()->getWinSize();
        float z = layer->getScale() > 0 ? layer->getScale() : 1.f;
        auto p = layer->getPosition();
        return {(size.width / 2 - p.x) / z, (size.height / 2 - p.y) / z - GROUND_OFFSET};
    }

    // Scroll so the level point (x, y) is at the center of the screen. The zoom is left alone.
    void moveCamera(LevelEditorLayer* lel, float x, float y) {
        auto layer = lel->m_objectLayer;
        auto size = CCDirector::get()->getWinSize();
        float z = layer->getScale() > 0 ? layer->getScale() : 1.f;
        CCPoint want{size.width / 2 - x * z, size.height / 2 - (y + GROUND_OFFSET) * z};
        auto have = layer->getPosition();
        lel->m_editorUI->moveGamelayer(CCPoint{want.x - have.x, want.y - have.y});
    }

    // Everything on the pause menu that is drawn or clickable, in screen coordinates.
    void collectBoxes(CCNode* node, CCSize const& screen, std::vector<kip::Box>& out) {
        auto children = node->getChildren();
        if (!children) return;
        for (auto child : CCArrayExt<CCNode*>(children)) {
            if (!child->isVisible()) continue;
            bool leaf = typeinfo_cast<CCMenuItem*>(child) || typeinfo_cast<CCLabelBMFont*>(child) || typeinfo_cast<CCSprite*>(child);
            if (!leaf) {
                collectBoxes(child, screen, out);
                continue;
            }
            auto bb = child->boundingBox();
            auto lo = node->convertToWorldSpace(bb.origin);
            auto hi = node->convertToWorldSpace(CCPoint{bb.origin.x + bb.size.width, bb.origin.y + bb.size.height});
            kip::Box box{std::min(lo.x, hi.x), std::min(lo.y, hi.y), std::fabs(hi.x - lo.x), std::fabs(hi.y - lo.y)};
            // Skip empty nodes and full-screen backgrounds, which would block every spot.
            if (box.w < 1 || box.h < 1) continue;
            if (box.w > screen.width * 0.8f && box.h > screen.height * 0.8f) continue;
            out.push_back(box);
        }
    }
}

class GoToPopup : public geode::Popup {
protected:
    Ref<EditorPauseLayer> m_pause;
    Ref<LevelEditorLayer> m_editor;
    TextInput* m_xInput = nullptr;
    TextInput* m_yInput = nullptr;
    float m_unit = 1.f;

    bool init(LevelEditorLayer* editor, EditorPauseLayer* pause) {
        if (!Popup::init(260.f, 160.f)) return false;
        m_editor = editor;
        m_pause = pause;
        m_unit = Mod::get()->getSettingValue<bool>("use-blocks") ? BLOCK : 1.f;

        this->setTitle("Go To Position");

        auto hint = CCLabelBMFont::create(m_unit == BLOCK ? "in blocks (1 block = 30 units)" : "in editor units (1 block = 30)", "chatFont.fnt");
        hint->setScale(0.6f);
        hint->setOpacity(160);
        m_mainLayer->addChildAtPosition(hint, Anchor::Center, ccp(0, 30));

        auto cam = readCamera(editor);

        m_xInput = TextInput::create(100.f, "X");
        m_xInput->setLabel("X");
        m_xInput->setCommonFilter(CommonFilter::Float);
        m_xInput->setMaxCharCount(10);
        m_xInput->setString(kip::formatCoord(cam.x / m_unit));
        m_mainLayer->addChildAtPosition(m_xInput, Anchor::Center, ccp(-58, 0));

        m_yInput = TextInput::create(100.f, "Y");
        m_yInput->setLabel("Y");
        m_yInput->setCommonFilter(CommonFilter::Float);
        m_yInput->setMaxCharCount(10);
        m_yInput->setString(kip::formatCoord(cam.y / m_unit));
        m_mainLayer->addChildAtPosition(m_yInput, Anchor::Center, ccp(58, 0));

        auto go = CCMenuItemSpriteExtra::create(ButtonSprite::create("Go"), this, menu_selector(GoToPopup::onGo));
        m_buttonMenu->addChildAtPosition(go, Anchor::Bottom, ccp(0, 30));

        return true;
    }

    void onGo(CCObject*) {
        auto x = kip::parseCoord(m_xInput->getString());
        auto y = kip::parseCoord(m_yInput->getString());
        if (!x || !y) {
            Notification::create("Enter a number for both X and Y", NotificationIcon::Error, 1.5f)->show();
            return;
        }
        moveCamera(m_editor, *x * m_unit, *y * m_unit);

        // Close this popup and the pause menu, so the new view is visible right away.
        auto pause = m_pause;
        this->onClose(nullptr);
        if (pause) pause->onResume(nullptr);

        auto now = readCamera(m_editor);
        Notification::create(
            fmt::format("Camera at X {}  Y {}", kip::formatCoord(now.x / m_unit), kip::formatCoord(now.y / m_unit)),
            NotificationIcon::Success, 1.5f
        )->show();
    }

public:
    static GoToPopup* create(LevelEditorLayer* editor, EditorPauseLayer* pause) {
        auto ret = new GoToPopup();
        if (ret->init(editor, pause)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// Adds the Go To button to a finished pause menu. Called one frame after the menu is built, so other mods
// (BetterEdit and friends hook the same menu) have completely finished with it first.
static void addGoToButton(EditorPauseLayer* layer) {
    // The menu may already be closed by the time this runs.
    if (!layer || !layer->getParent() || !layer->m_editorLayer) return;
    if (layer->getChildByID("kipiszke.editor-goto/menu")) return;

    auto screen = CCDirector::get()->getWinSize();

    // Measure what is already on the pause menu, then put the button where nothing is.
    std::vector<kip::Box> taken;
    collectBoxes(layer, screen, taken);

    auto sprite = ButtonSprite::create("Go To", "goldFont.fnt", "GJ_button_01.png", 0.6f);
    Ref<EditorPauseLayer> pause = layer;
    auto button = CCMenuItemExt::createSpriteExtra(sprite, [pause](CCMenuItemSpriteExtra*) {
        if (pause && pause->m_editorLayer) GoToPopup::create(pause->m_editorLayer, pause)->show();
    });
    auto size = sprite->getContentSize();
    auto [cx, cy] = kip::pickFreeSpot(screen.width, screen.height, size.width, size.height, taken);

    auto menu = CCMenu::create();
    menu->setID("kipiszke.editor-goto/menu");
    menu->setPosition(0, 0);
    // Use the same touch priority as the pause menu's own buttons, so clicks reach ours.
    if (auto existing = layer->getChildByType<CCMenu>(0)) menu->setTouchPriority(existing->getTouchPriority());
    button->setPosition(cx, cy);
    menu->addChild(button);
    layer->addChild(menu, 100);
}

class $modify(KipPauseLayer, EditorPauseLayer) {
    void customSetup() {
        EditorPauseLayer::customSetup();
        // Add our button one frame later: other editor mods also change this menu while it is being built,
        // and by then everything is in place, so the button also avoids their buttons.
        queueInMainThread([layer = Ref<EditorPauseLayer>(this)] { addGoToButton(layer); });
    }
};
