#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/web.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace geode::prelude;

namespace {
    struct Video {
        std::string id;
        std::string title;
        std::string description;
        std::string date;
        std::string url;
        std::string thumbnailUrl;
    };

    constexpr auto FEED_URL = "https://www.youtube.com/feeds/videos.xml?channel_id=";

    // ---------- URL y channelId ----------

    std::string trim(std::string const& s) {
        auto const first = s.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return "";
        auto const last = s.find_last_not_of(" \t\r\n");
        return s.substr(first, last - first + 1);
    }

    std::optional<std::string> youtubePath(std::string url) {
        url = trim(url);
        for (std::string_view scheme : { "https://", "http://" }) {
            if (url.starts_with(scheme)) {
                url.erase(0, scheme.size());
                break;
            }
        }
        for (std::string_view host : { "www.youtube.com", "m.youtube.com", "youtube.com" }) {
            if (url.starts_with(host)) {
                auto path = url.substr(host.size());
                if (path.starts_with("/")) return path;
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    bool isChannelId(std::string_view id) {
        return id.size() == 24 && id.starts_with("UC") &&
            std::all_of(id.begin(), id.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_' || c == '-';
            });
    }

    std::optional<std::string> findChannelId(std::string_view html) {
        for (std::string_view marker : {
            std::string_view("<link rel=\"canonical\" href=\"https://www.youtube.com/channel/"),
            std::string_view("channel_id="),
            std::string_view("\"externalId\":\""),
            std::string_view("\"channelId\":\"")
        }) {
            for (auto pos = html.find(marker); pos != std::string_view::npos;
                 pos = html.find(marker, pos + 1)) {
                if (pos + marker.size() + 24 <= html.size()) {
                    auto const id = html.substr(pos + marker.size(), 24);
                    if (isChannelId(id)) return std::string(id);
                }
            }
        }
        return std::nullopt;
    }

    // ---------- XML ----------

    void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        }
        else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
        else if (cp <= 0x10FFFF) {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    std::string decodeEntities(std::string_view in) {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] != '&') {
                out += in[i];
                continue;
            }
            auto const end = in.find(';', i);
            if (end == std::string_view::npos || end - i > 10) {
                out += '&';
                continue;
            }
            auto const name = in.substr(i + 1, end - i - 1);
            if (name == "amp") out += '&';
            else if (name == "lt") out += '<';
            else if (name == "gt") out += '>';
            else if (name == "quot") out += '"';
            else if (name == "apos") out += '\'';
            else if (name.starts_with("#")) {
                bool const hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
                auto const digits = name.substr(hex ? 2 : 1);
                unsigned cp = 0;
                auto const res = std::from_chars(
                    digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10
                );
                if (res.ec == std::errc()) appendUtf8(out, cp);
            }
            else {
                out += in.substr(i, end - i + 1);
            }
            i = end;
        }
        return out;
    }

    std::string_view between(std::string_view text, std::string_view open, std::string_view close) {
        auto start = text.find(open);
        if (start == std::string_view::npos) return {};
        start += open.size();
        auto const end = text.find(close, start);
        if (end == std::string_view::npos) return {};
        return text.substr(start, end - start);
    }

    std::string alternateHref(std::string_view entry) {
        for (auto pos = entry.find("<link"); pos != std::string_view::npos;
             pos = entry.find("<link", pos + 1)) {
            auto const end = entry.find('>', pos);
            if (end == std::string_view::npos) break;
            auto const tag = entry.substr(pos, end - pos);
            if (tag.find("rel=\"alternate\"") != std::string_view::npos) {
                return decodeEntities(between(tag, "href=\"", "\""));
            }
        }
        return "";
    }

    std::string extractVideoId(std::string_view entry, std::string_view url) {
        auto id = between(entry, "<yt:videoId>", "</yt:videoId>");
        if (!id.empty()) return std::string(id);

        auto pos = url.find("v=");
        if (pos != std::string_view::npos) {
            auto sub = url.substr(pos + 2);
            auto amp = sub.find('&');
            return std::string(amp == std::string_view::npos ? sub : sub.substr(0, amp));
        }
        return "";
    }

    std::vector<Video> parseFeed(std::string_view xml, size_t max) {
        std::vector<Video> videos;
        size_t pos = 0;
        while (videos.size() < max) {
            auto const start = xml.find("<entry>", pos);
            if (start == std::string_view::npos) break;
            auto const end = xml.find("</entry>", start);
            if (end == std::string_view::npos) break;
            auto const entry = xml.substr(start, end - start);
            pos = end + 8;

            Video v;
            v.title = decodeEntities(between(entry, "<title>", "</title>"));
            v.description = decodeEntities(between(entry, "<media:description>", "</media:description>"));
            auto pub = between(entry, "<published>", "</published>");
            v.date = pub.size() >= 10 ? std::string(pub.substr(0, 10)) : "";
            v.url = alternateHref(entry);
            v.id = extractVideoId(entry, v.url);
            if (!v.id.empty()) {
                v.thumbnailUrl = fmt::format("https://i.ytimg.com/vi/{}/hqdefault.jpg", v.id);
            }

            if (!v.title.empty() && v.url.starts_with("https://www.youtube.com/")) {
                videos.push_back(std::move(v));
            }
        }
        return videos;
    }

    std::string shorten(std::string const& s, size_t maxChars) {
        size_t chars = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80 && ++chars > maxChars) {
                return s.substr(0, i) + "...";
            }
        }
        return s;
    }

    web::WebRequest makeRequest() {
        auto req = web::WebRequest();
        req.userAgent("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/131.0 Safari/537.36");
        req.header("Accept-Language", "es-ES,es;q=0.9,en;q=0.8");
        req.header("Cookie", "SOCS=CAI");
        req.timeout(std::chrono::seconds(15));
        return req;
    }
}

namespace ytnews {

// ---------- Popup estilo News ----------

class YTNewsPopup : public geode::Popup {
protected:
    static constexpr float WIDTH = 410.f;
    static constexpr float HEIGHT = 295.f;

    async::TaskHolder<web::WebResponse> m_pageTask;
    async::TaskHolder<web::WebResponse> m_feedTask;
    async::TaskHolder<web::WebResponse> m_thumbTask;

    std::vector<Video> m_videos;
    size_t m_index = 0;
    size_t m_max = 10;
    int m_feedAttempts = 0;

    CCLabelBMFont* m_counter = nullptr;
    CCLabelBMFont* m_dateLabel = nullptr;
    CCLabelBMFont* m_titleLabel = nullptr;
    CCLabelBMFont* m_descLabel = nullptr;
    CCNode* m_thumbContainer = nullptr;
    CCMenuItemSpriteExtra* m_prevBtn = nullptr;
    CCMenuItemSpriteExtra* m_nextBtn = nullptr;
    CCMenuItemSpriteExtra* m_thumbBtn = nullptr;
    geode::Label* m_status = nullptr;

    bool init() {
        if (!Popup::init(WIDTH, HEIGHT)) return false;

        this->setTitle("NEWS");
        auto const size = m_mainLayer->getContentSize();

        auto panel = cocos2d::extension::CCScale9Sprite::create("square02b_001.png");
        panel->setContentSize({ WIDTH - 36.f, HEIGHT - 66.f });
        panel->setColor({ 110, 68, 38 });
        panel->setOpacity(220);
        panel->setPosition({ size.width / 2.f, size.height / 2.f - 10.f });
        m_mainLayer->addChild(panel);

        m_counter = CCLabelBMFont::create("0 OF 0", "goldFont.fnt");
        m_counter->setScale(0.65f);
        m_counter->setAnchorPoint({ 1.f, 0.5f });
        m_counter->setPosition({ WIDTH - 28.f, HEIGHT - 45.f });
        m_mainLayer->addChild(m_counter);

        m_dateLabel = CCLabelBMFont::create("", "goldFont.fnt");
        m_dateLabel->setScale(0.55f);
        m_dateLabel->setAnchorPoint({ 0.f, 0.5f });
        m_dateLabel->setPosition({ 34.f, HEIGHT - 68.f });
        m_mainLayer->addChild(m_dateLabel);

        m_titleLabel = CCLabelBMFont::create("", "bigFont.fnt");
        m_titleLabel->setScale(0.55f);
        m_titleLabel->setAnchorPoint({ 0.f, 0.5f });
        m_titleLabel->setPosition({ 34.f, HEIGHT - 90.f });
        m_mainLayer->addChild(m_titleLabel);

        m_descLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_descLabel->setScale(0.6f);
        m_descLabel->setAnchorPoint({ 0.f, 1.f });
        m_descLabel->setPosition({ 34.f, HEIGHT - 108.f });
        m_mainLayer->addChild(m_descLabel);

        m_thumbContainer = CCNode::create();
        m_thumbContainer->setPosition({ size.width / 2.f, 88.f });
        m_mainLayer->addChild(m_thumbContainer);

        auto navMenu = CCMenu::create();
        navMenu->setPosition({ 0.f, 0.f });
        m_mainLayer->addChild(navMenu, 5);

        auto prevSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
        m_prevBtn = CCMenuItemSpriteExtra::create(prevSpr, this, menu_selector(YTNewsPopup::onPrev));
        m_prevBtn->setPosition({ 14.f, size.height / 2.f });
        navMenu->addChild(m_prevBtn);

        auto nextSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
        nextSpr->setFlipX(true);
        m_nextBtn = CCMenuItemSpriteExtra::create(nextSpr, this, menu_selector(YTNewsPopup::onNext));
        m_nextBtn->setPosition({ WIDTH - 14.f, size.height / 2.f });
        navMenu->addChild(m_nextBtn);

        m_status = geode::Label::create("Cargando noticias...", "bigFont.fnt");
        m_status->setPosition({ size.width / 2.f, size.height / 2.f - 10.f });
        m_status->setLimitLabelWidth(WIDTH - 80.f, 0.5f, 0.2f);
        m_mainLayer->addChild(m_status, 10);

        this->setNavigationVisible(false);
        this->load();
        return true;
    }

    void setNavigationVisible(bool visible) {
        if (m_prevBtn) m_prevBtn->setVisible(visible);
        if (m_nextBtn) m_nextBtn->setVisible(visible);
        if (m_counter) m_counter->setVisible(visible);
    }

    void showStatus(std::string const& text) {
        this->setNavigationVisible(false);
        m_dateLabel->setString("");
        m_titleLabel->setString("");
        m_descLabel->setString("");
        m_thumbContainer->removeAllChildren();
        m_status->setString(text.c_str());
        m_status->setLimitLabelWidth(WIDTH - 80.f, 0.5f, 0.2f);
        m_status->setVisible(true);
    }

    void load() {
        m_max = static_cast<size_t>(std::clamp<int64_t>(
            Mod::get()->getSettingValue<int64_t>("max-videos"), 1, 20
        ));

        auto const path = youtubePath(Mod::get()->getSettingValue<std::string>("channel-url"));
        if (!path || *path == "/") {
            this->showStatus("Configura la URL de un canal en los ajustes del mod");
            return;
        }

        if (path->starts_with("/channel/")) {
            auto const id = path->substr(9, 24);
            if (isChannelId(id)) this->fetchFeed(id);
            else this->showStatus("El ID del canal no es válido");
            return;
        }

        if (!path->starts_with("/@") && !path->starts_with("/c/") && !path->starts_with("/user/")) {
            this->showStatus("Usa un enlace /@usuario o /channel/UC...");
            return;
        }

        WeakRef<YTNewsPopup> weak = this;
        m_pageTask.spawn(
            makeRequest().get("https://www.youtube.com" + *path),
            [weak](web::WebResponse res) {
                auto self = weak.lock();
                if (!self || !self->getParent()) return;

                if (!res.ok()) {
                    self->showStatus(fmt::format("No se pudo abrir el canal (HTTP {})", res.code()));
                    return;
                }
                auto const id = findChannelId(res.string().unwrapOr(""));
                if (!id) {
                    self->showStatus("No se encontró el ID del canal");
                    return;
                }
                self->fetchFeed(*id);
            }
        );
    }

    void fetchFeed(std::string const& id) {
        ++m_feedAttempts;
        WeakRef<YTNewsPopup> weak = this;
        m_feedTask.spawn(
            makeRequest().get(FEED_URL + id),
            [weak, id](web::WebResponse res) {
                auto self = weak.lock();
                if (!self || !self->getParent()) return;

                if (!res.ok()) {
                    if (self->m_feedAttempts < 3) {
                        queueInMainThread([weak, id] {
                            auto popup = weak.lock();
                            if (popup && popup->getParent()) popup->fetchFeed(id);
                        });
                        return;
                    }
                    self->showStatus(fmt::format("El feed de YouTube no responde (HTTP {})", res.code()));
                    return;
                }

                self->m_videos = parseFeed(res.string().unwrapOr(""), self->m_max);
                if (self->m_videos.empty()) {
                    self->showStatus("No se encontraron videos");
                    return;
                }
                self->m_index = 0;
                self->renderCurrentVideo();
            }
        );
    }

    void renderCurrentVideo() {
        if (m_videos.empty()) return;

        m_status->setVisible(false);
        this->setNavigationVisible(true);

        auto const& video = m_videos[m_index];
        m_counter->setString(fmt::format("{} OF {}", m_index + 1, m_videos.size()).c_str());
        m_dateLabel->setString(video.date.c_str());

        auto shortTitle = shorten(video.title, 44);
        m_titleLabel->setString(shortTitle.c_str());
        m_titleLabel->limitLabelWidth(WIDTH - 70.f, 0.58f, 0.25f);

        auto cleanDesc = video.description;
        std::replace(cleanDesc.begin(), cleanDesc.end(), '\n', ' ');
        m_descLabel->setString(shorten(cleanDesc, 110).c_str());

        m_prevBtn->setEnabled(m_index > 0);
        m_nextBtn->setEnabled(m_index + 1 < m_videos.size());

        this->buildThumbnailCard(video);
    }

    void buildThumbnailCard(Video const& video) {
        m_thumbContainer->removeAllChildren();
        m_thumbTask.cancel();

        constexpr float TW = 230.f;
        constexpr float TH = 128.f;

        auto menu = CCMenu::create();
        menu->setPosition({ 0.f, 0.f });

        auto placeholder = cocos2d::extension::CCScale9Sprite::create("square02b_001.png");
        placeholder->setContentSize({ TW, TH });
        placeholder->setColor({ 20, 20, 20 });
        placeholder->setOpacity(220);

        auto playIcon = CCSprite::createWithSpriteFrameName("GJ_playBtn2_001.png");
        if (playIcon) {
            playIcon->setScale(0.75f);
            playIcon->setPosition({ TW / 2.f, TH / 2.f });
            placeholder->addChild(playIcon, 2);
        }

        m_thumbBtn = CCMenuItemSpriteExtra::create(
            placeholder, this, menu_selector(YTNewsPopup::onRequestOpenVideo)
        );
        menu->addChild(m_thumbBtn);
        m_thumbContainer->addChild(menu);

        if (video.thumbnailUrl.empty()) return;

        size_t const expectedIndex = m_index;
        WeakRef<YTNewsPopup> weak = this;
        m_thumbTask.spawn(
            makeRequest().get(video.thumbnailUrl),
            [weak, expectedIndex, TW, TH](web::WebResponse res) {
                auto self = weak.lock();
                if (!self || !self->getParent() || self->m_index != expectedIndex || !res.ok()) return;

                auto data = res.data();
                if (data.empty()) return;

                auto image = new CCImage();
                if (!image->initWithImageData(data.data(), static_cast<int>(data.size()))) {
                    image->release();
                    return;
                }
                auto texture = new CCTexture2D();
                if (!texture->initWithImage(image)) {
                    image->release();
                    texture->release();
                    return;
                }
                image->release();

                auto sprite = CCSprite::createWithTexture(texture);
                texture->release();
                if (!sprite) return;

                float const sx = TW / sprite->getContentSize().width;
                float const sy = TH / sprite->getContentSize().height;
                sprite->setScaleX(sx);
                sprite->setScaleY(sy);
                sprite->setPosition({ TW / 2.f, TH / 2.f });

                auto playOverlay = CCSprite::createWithSpriteFrameName("GJ_playBtn2_001.png");
                if (playOverlay) {
                    playOverlay->setScale(0.72f);
                    playOverlay->setPosition({ TW / 2.f, TH / 2.f });
                    sprite->addChild(playOverlay, 2);
                }

                self->m_thumbContainer->removeAllChildren();
                auto menu = CCMenu::create();
                menu->setPosition({ 0.f, 0.f });
                auto btn = CCMenuItemSpriteExtra::create(
                    sprite, self.data(), menu_selector(YTNewsPopup::onRequestOpenVideo)
                );
                menu->addChild(btn);
                self->m_thumbContainer->addChild(menu);
            }
        );
    }

    void onPrev(CCObject*) {
        if (m_index > 0) {
            --m_index;
            this->renderCurrentVideo();
        }
    }

    void onNext(CCObject*) {
        if (m_index + 1 < m_videos.size()) {
            ++m_index;
            this->renderCurrentVideo();
        }
    }

    void onRequestOpenVideo(CCObject*) {
        if (m_index >= m_videos.size()) return;
        std::string const url = m_videos[m_index].url;

        geode::createQuickPopup(
            "OPEN YOUTUBE",
            "Watch this video on YouTube?",
            "CANCEL",
            "OPEN",
            [url](auto*, bool btn2) {
                if (btn2) {
                    web::openLinkInBrowser(url);
                }
            }
        );
    }

public:
    static YTNewsPopup* create() {
        auto ret = new YTNewsPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

} // namespace ytnews

// ---------- Botón en el menú principal ----------

class $modify(NewsMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;

        if (Mod::get()->getSettingValue<bool>("replace-original-news")) {
            if (auto nativeNews = this->getChildByID("news-button")) {
                nativeNews->setVisible(false);
            }
        }

        auto menu = this->getChildByID("bottom-menu");
        if (!menu) return true;

        auto sprite = CircleButtonSprite::createWithSpriteFrameName(
            "gj_ytIcon_001.png", 1.f, CircleBaseColor::Green, CircleBaseSize::MediumAlt
        );
        auto button = CCMenuItemSpriteExtra::create(
            sprite, this, menu_selector(NewsMenuLayer::onYouTubeNews)
        );
        button->setID("youtube-news-button"_spr);
        menu->addChild(button);
        menu->updateLayout();

        return true;
    }

    void onYouTubeNews(CCObject*) {
        if (auto popup = ytnews::YTNewsPopup::create()) {
            popup->show();
        }
    }
};
