#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/utils/web.hpp>
#include <sstream>

using namespace geode::prelude;

static std::set<int> parseIds(std::string const& s) {
	std::set<int> out;
	std::stringstream ss(s);
	std::string tok;
	while (std::getline(ss, tok, ',')) {
		if (auto n = numFromString<int>(tok)) out.insert(n.unwrap());
	}
	return out;
}

class DecoPopup : public geode::Popup<> {
protected:
	TextInput* m_input = nullptr;
	CCMenuItemSpriteExtra* m_btn = nullptr;
	EventListener<web::WebTask> m_listener;

	bool setup() override {
		this->setTitle("AI Auto Deco");
		auto size = m_mainLayer->getContentSize();

		m_input = TextInput::create(300.f, "Opisz dekorację, np. neonowy cyberpunk...", "chatFont.fnt");
		m_input->setCommonFilter(CommonFilter::Any);
		m_input->setMaxCharCount(400);
		m_input->setPosition({size.width / 2, size.height / 2 + 15.f});
		m_mainLayer->addChild(m_input);

		m_btn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("Dekoruj"), this, menu_selector(DecoPopup::onGo)
		);
		m_btn->setPosition({size.width / 2, 35.f});
		m_buttonMenu->addChild(m_btn);

		m_listener.bind([this](web::WebTask::Event* e) {
			if (auto* res = e->getValue()) this->onResponse(res);
		});
		return true;
	}

	void onGo(CCObject*) {
		auto editor = LevelEditorLayer::get();
		if (!editor) return;

		auto key = Mod::get()->getSettingValue<std::string>("api-key");
		if (key.empty()) {
			FLAlertLayer::create("Brak klucza", "Wpisz klucz API w ustawieniach moda.", "OK")->show();
			return;
		}
		auto prompt = m_input->getString();
		if (prompt.empty()) return;

		// Zbierz układ poziomu: zaznaczone obiekty, a jeśli brak - wszystkie.
		std::vector<GameObject*> objs;
		if (auto ui = EditorUI::get()) {
			if (auto sel = ui->getSelectedObjects()) {
				for (auto o : CCArrayExt<GameObject*>(sel)) objs.push_back(o);
			}
		}
		if (objs.empty()) {
			for (auto o : CCArrayExt<GameObject*>(editor->m_objects)) objs.push_back(o);
		}

		matjson::Value layout = matjson::Value::array();
		size_t n = 0;
		for (auto o : objs) {
			if (n++ >= 400) break; // limit rozmiaru zapytania
			matjson::Value v;
			v["id"] = o->m_objectID;
			v["x"] = static_cast<int>(o->getPositionX() / 30.f);
			v["y"] = static_cast<int>(o->getPositionY() / 30.f);
			layout.push(v);
		}

		auto allowed = Mod::get()->getSettingValue<std::string>("allowed-ids");
		auto maxObj = Mod::get()->getSettingValue<int64_t>("max-objects");

		std::string system =
			"Jesteś asystentem dekorującym poziomy Geometry Dash. Dostajesz układ obiektów "
			"(id, x, y w jednostkach siatki, 1 jednostka = 1 blok) oraz opis stylu od gracza. "
			"Zwróć WYŁĄCZNIE tablicę JSON (bez markdown, bez komentarzy) obiektów dekoracyjnych: "
			"[{\"id\":int,\"x\":number,\"y\":number,\"rot\":number,\"scale\":number}]. "
			"Używaj tylko ID z listy: " + allowed + ". "
			"Nie umieszczaj dekoracji w miejscach zajętych przez istniejące obiekty ani w trasie gracza. "
			"Maksymalnie " + std::to_string(maxObj) + " obiektów. scale w zakresie 0.3-3.";

		std::string user = "Styl: " + prompt + "\nUkład: " + layout.dump(matjson::NO_INDENT);

		matjson::Value body;
		body["model"] = Mod::get()->getSettingValue<std::string>("model");
		body["max_tokens"] = 8000;
		body["system"] = system;
		matjson::Value msg;
		msg["role"] = "user";
		msg["content"] = user;
		body["messages"] = matjson::Value::array();
		body["messages"].push(msg);

		web::WebRequest req;
		req.header("x-api-key", key);
		req.header("anthropic-version", "2023-06-01");
		req.header("content-type", "application/json");
		req.bodyJSON(body);
		req.timeout(std::chrono::seconds(120));

		m_btn->setEnabled(false);
		m_listener.setFilter(req.post("https://api.anthropic.com/v1/messages"));
		Notification::create("AI myśli...", NotificationIcon::Loading, 2.f)->show();
	}

	void onResponse(web::WebResponse* res) {
		m_btn->setEnabled(true);
		if (!res->ok()) {
			FLAlertLayer::create("Błąd API",
				fmt::format("Kod {}: {}", res->code(), res->string().unwrapOr("")), "OK")->show();
			return;
		}
		auto json = res->json();
		if (!json) { Notification::create("Zła odpowiedź", NotificationIcon::Error)->show(); return; }

		auto text = (*json)["content"][0]["text"].asString().unwrapOr("");
		// utnij ewentualne ```json
		auto a = text.find('['), b = text.rfind(']');
		if (a == std::string::npos || b == std::string::npos) {
			Notification::create("AI nie zwróciło JSON", NotificationIcon::Error)->show();
			return;
		}
		auto parsed = matjson::parse(text.substr(a, b - a + 1));
		if (!parsed) { Notification::create("Nie udało się sparsować JSON", NotificationIcon::Error)->show(); return; }

		auto editor = LevelEditorLayer::get();
		if (!editor) return;

		auto allowed = parseIds(Mod::get()->getSettingValue<std::string>("allowed-ids"));
		auto maxObj = Mod::get()->getSettingValue<int64_t>("max-objects");
		int placed = 0;

		for (auto const& item : parsed.unwrap().asArray().unwrapOr(std::vector<matjson::Value>{})) {
			if (placed >= maxObj) break;
			int id = item["id"].asInt().unwrapOr(0);
			if (!allowed.count(id)) continue; // filtr bezpieczeństwa
			float x = item["x"].asDouble().unwrapOr(0) * 30.f;
			float y = item["y"].asDouble().unwrapOr(0) * 30.f;
			float rot = item["rot"].asDouble().unwrapOr(0);
			float sc = std::clamp<float>(item["scale"].asDouble().unwrapOr(1), 0.3f, 3.f);

			auto obj = editor->createObject(id, {x, y}, false);
			if (!obj) continue;
			obj->setRotation(rot);
			obj->setScale(sc);
			placed++;
		}
		Notification::create(fmt::format("Dodano {} obiektów", placed), NotificationIcon::Success)->show();
		this->onClose(nullptr);
	}

public:
	static DecoPopup* create() {
		auto ret = new DecoPopup();
		if (ret->initAnchored(340.f, 170.f)) { ret->autorelease(); return ret; }
		delete ret;
		return nullptr;
	}
};

class $modify(AIDecoPause, EditorPauseLayer) {
	bool init(LevelEditorLayer* layer) {
		if (!EditorPauseLayer::init(layer)) return false;
		auto menu = CCMenu::create();
		auto btn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("AI Deco"), this, menu_selector(AIDecoPause::onAIDeco)
		);
		menu->addChild(btn);
		menu->setPosition({70.f, 40.f});
		this->addChild(menu);
		return true;
	}
	void onAIDeco(CCObject*) {
		if (auto p = DecoPopup::create()) p->show();
	}
};
