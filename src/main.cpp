#include <Geode/Geode.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Label.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>

#include <algorithm>
#include <chrono>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace geode::prelude;

static std::string const SYSTEM_PROMPT = R"PROMPT(You are the decoration engine of a Geometry Dash level editor mod.
You receive: a JSON list of the selected objects (the "structure") with fields id, x, y, rot, scale; its bounding box; a list of allowed object IDs; a maximum number of new objects; and the user's request.

World units: 30 units = 1 block. Positions are absolute editor coordinates. Rotation is in degrees.

Reply with ONLY a JSON object, no markdown fences, no extra text:
{"message":"one short sentence describing what you did","objects":[{"id":int,"x":number,"y":number,"rot":number,"scale":number}]}

Rules:
- The "message" must be plain ASCII: no accents, no emojis. Write it in the user's language.
- Use ONLY IDs from the allowed list.
- Never move, replace or delete the existing structure; only add new objects.
- Place decoration around, behind and on the edges of the structure, following the user's style request. Keep it coherent: symmetry, repeated patterns, frames, corners, borders.
- Snap x and y to multiples of 7.5 when possible.
- Do not exceed the maximum number of new objects.
- scale is 1.0 by default; use values between 0.25 and 3.
)PROMPT";

static std::set<int> parseIds(std::string const& s) {
	std::set<int> out;
	std::stringstream ss(s);
	std::string tok;
	while (std::getline(ss, tok, ',')) {
		try { out.insert(std::stoi(tok)); } catch (...) {}
	}
	return out;
}

class AIChatPopup : public geode::Popup {
protected:
	TextInput* m_input = nullptr;
	geode::Label* m_status = nullptr;
	async::TaskHolder<web::WebResponse> m_task;
	std::set<int> m_allowed;
	size_t m_maxObjects = 250;
	bool m_busy = false;

	bool init() {
		if (!Popup::init(360.f, 230.f)) return false;

		this->setTitle("AutoDeco IA");
		auto size = m_mainLayer->getContentSize();

		m_status = geode::Label::create(
			"Selecciona tu estructura, describe como decorarla y pulsa Decorar.",
			"chatFont.fnt"
		);
		m_status->setScale(0.6f);
		m_status->setMaxWidth(320.f / 0.6f);
		m_status->setAlignment(geode::Label::Alignment::Center);
		m_mainLayer->addChildAtPosition(m_status, Anchor::Center, {0.f, 25.f});

		m_input = TextInput::create(size.width - 40.f, "Ej: estilo neon azul con luces y bordes", "chatFont.fnt");
		m_input->setMaxCharCount(400);
		m_input->setCommonFilter(CommonFilter::Text);
		m_mainLayer->addChildAtPosition(m_input, Anchor::Bottom, {0.f, 70.f});

		auto btn = CCMenuItemExt::createSpriteExtra(
			ButtonSprite::create("Decorar"),
			[this](CCMenuItemSpriteExtra*) { this->onSend(); }
		);
		m_buttonMenu->addChildAtPosition(btn, Anchor::Bottom, {0.f, 30.f});

		return true;
	}

	void setStatus(std::string text) {
		if (text.size() > 220) text = text.substr(0, 220);
		m_status->setText(std::move(text));
	}

	void onSend() {
		if (m_busy) return;

		std::string prompt = std::string(m_input->getString());
		if (prompt.empty()) return setStatus("Escribe como quieres la decoracion.");

		auto key = Mod::get()->getSettingValue<std::string>("api-key");
		if (key.empty()) return setStatus("Falta tu API key: Geode > AutoDeco IA > Ajustes.");

		auto editor = LevelEditorLayer::get();
		auto ui = EditorUI::get();
		if (!editor || !ui) return;

		auto sel = ui->getSelectedObjects();
		if (!sel || sel->count() == 0) return setStatus("Selecciona primero los objetos de la estructura.");
		if (sel->count() > 400) return setStatus("Seleccion demasiado grande (maximo 400 objetos).");

		m_allowed = parseIds(Mod::get()->getSettingValue<std::string>("palette"));
		m_maxObjects = static_cast<size_t>(Mod::get()->getSettingValue<int64_t>("max-objects"));

		std::vector<matjson::Value> list;
		float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
		for (auto obj : CCArrayExt<GameObject*>(sel)) {
			m_allowed.insert(obj->m_objectID);
			float x = obj->getPositionX();
			float y = obj->getPositionY();
			minX = std::min(minX, x); maxX = std::max(maxX, x);
			minY = std::min(minY, y); maxY = std::max(maxY, y);
			list.push_back(matjson::makeObject({
				{"id", obj->m_objectID},
				{"x", static_cast<double>(x)},
				{"y", static_cast<double>(y)},
				{"rot", static_cast<double>(obj->getRotation())},
				{"scale", static_cast<double>(obj->getScaleX())}
			}));
		}
		matjson::Value objs = list;

		std::string ids;
		for (auto id : m_allowed) ids += (ids.empty() ? "" : ",") + std::to_string(id);

		auto content = fmt::format(
			"Structure: {}\nBounding box: x[{},{}] y[{},{}]\nAllowed IDs: {}\nMax new objects: {}\nUser request: {}",
			objs.dump(0), minX, maxX, minY, maxY, ids, m_maxObjects, prompt
		);

		auto body = matjson::makeObject({
			{"model", Mod::get()->getSettingValue<std::string>("model")},
			{"max_tokens", 8000},
			{"system", SYSTEM_PROMPT},
			{"messages", std::vector<matjson::Value>{
				matjson::makeObject({{"role", "user"}, {"content", content}})
			}}
		});

		auto req = web::WebRequest();
		req.header("x-api-key", key);
		req.header("anthropic-version", "2023-06-01");
		req.header("Content-Type", "application/json");
		req.bodyJSON(body);
		req.timeout(asp::Duration::fromSecs(90));

		m_busy = true;
		setStatus("Pensando la decoracion...");

		// El TaskHolder es miembro del popup: si cierras el popup, la peticion se cancela
		// y el callback nunca se ejecuta (por eso capturar `this` es seguro).
		m_task.spawn(
			req.post("https://api.anthropic.com/v1/messages"),
			[this](web::WebResponse res) {
				this->onResponse(std::move(res));
			}
		);
	}

	void onResponse(web::WebResponse res) {
		m_busy = false;

		if (!res.ok()) {
			auto err = res.string().unwrapOr("");
			if (err.size() > 120) err = err.substr(0, 120);
			return setStatus(fmt::format("Error {}: {}", res.code(), err));
		}

		auto jsonRes = res.json();
		if (!jsonRes) return setStatus("Respuesta invalida del servidor.");
		auto root = jsonRes.unwrap();

		std::string text;
		auto contentRes = root["content"].asArray();
		if (contentRes) {
			auto blocks = contentRes.unwrap();
			for (auto& block : blocks) {
				if (block["type"].asString().unwrapOr("") == "text") {
					text += block["text"].asString().unwrapOr("");
				}
			}
		}
		if (text.empty()) return setStatus("La IA no devolvio texto. Intenta de nuevo.");

		applyDeco(text);
	}

	void applyDeco(std::string const& text) {
		auto a = text.find('{');
		auto b = text.rfind('}');
		if (a == std::string::npos || b == std::string::npos || b < a) {
			return setStatus("La IA no devolvio un formato valido. Intenta de nuevo.");
		}

		auto parsed = matjson::parse(text.substr(a, b - a + 1));
		if (!parsed) return setStatus("No pude leer la respuesta de la IA. Intenta de nuevo.");
		auto root = parsed.unwrap();

		auto editor = LevelEditorLayer::get();
		if (!editor) return;

		auto arrRes = root["objects"].asArray();
		if (!arrRes) return setStatus("La IA no devolvio objetos.");
		auto arr = arrRes.unwrap();

		auto created = CCArray::create();
		for (auto& o : arr) {
			if (static_cast<size_t>(created->count()) >= m_maxObjects) break;

			int id = static_cast<int>(o["id"].asInt().unwrapOr(0));
			if (!m_allowed.count(id)) continue;

			float x = static_cast<float>(o["x"].asDouble().unwrapOr(0.0));
			float y = static_cast<float>(o["y"].asDouble().unwrapOr(0.0));

			// Tercer parametro = noUndo. Con false, cada objeto queda registrado en el historial.
			auto obj = editor->createObject(id, CCPoint{x, y}, false);
			if (!obj) continue;

			obj->setRotation(static_cast<float>(o["rot"].asDouble().unwrapOr(0.0)));
			float sc = std::clamp(static_cast<float>(o["scale"].asDouble().unwrapOr(1.0)), 0.25f, 3.f);
			if (sc != 1.f) {
				obj->setScaleX(sc);
				obj->setScaleY(sc);
			}
			created->addObject(obj);
		}

		// Deja seleccionados los objetos nuevos: puedes borrarlos, moverlos o colorearlos de una vez.
		if (created->count() > 0) {
			if (auto ui = EditorUI::get()) ui->selectObjects(created, true);
		}

		auto msg = root["message"].asString().unwrapOr("Listo.");
		setStatus(fmt::format("{} ({} objetos nuevos, quedan seleccionados)", msg, created->count()));
	}

public:
	static AIChatPopup* create() {
		auto ret = new AIChatPopup();
		if (ret->init()) {
			ret->autorelease();
			return ret;
		}
		delete ret;
		return nullptr;
	}
};

class $modify(AutoDecoEditorUI, EditorUI) {
	bool init(LevelEditorLayer* lel) {
		if (!EditorUI::init(lel)) return false;

		auto win = CCDirector::get()->getWinSize();
		auto menu = CCMenu::create();
		menu->setPosition({0.f, 0.f});

		auto spr = CircleButtonSprite::create(
			CCLabelBMFont::create("IA", "goldFont.fnt"),
			CircleBaseColor::Green,
			CircleBaseSize::Medium
		);
		auto btn = CCMenuItemExt::createSpriteExtra(
			spr,
			[](CCMenuItemSpriteExtra*) {
				if (auto popup = AIChatPopup::create()) popup->show();
			}
		);
		btn->setPosition({40.f, win.height * 0.6f});

		// Efecto "flotante": sube y baja suavemente.
		btn->runAction(CCRepeatForever::create(CCSequence::create(
			CCEaseSineInOut::create(CCMoveBy::create(1.2f, {0.f, 6.f})),
			CCEaseSineInOut::create(CCMoveBy::create(1.2f, {0.f, -6.f})),
			nullptr
		)));

		menu->addChild(btn);
		this->addChild(menu, 100);
		return true;
	}
};
