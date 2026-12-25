// carasMotor1 · Que la cara de los demás jugadores la fabrique el propio Skyrim, sin PintarCara (main.cpp).
//
// Skyrim ya sabe fabricar la cara de un personaje con sus tintes, pero normalmente carga una hecha de antemano, y nuestros
// personajes no la tienen. Hacen falta dos cosas:
//   1) CarasDelMotor(1): el ajuste bUseFaceGenPreprocessedHeads a 0, solo en la memoria de esta partida (no toca ningún .ini).
//      Ojo: afecta a todos los personajes del juego, no solo a los jugadores.
//   2) PrepararCara(ficha, capas): poner los tintes en la ficha (ActorBase) del jugador ANTES de que aparezca. En una ficha
//      cada tinte va por el número que tiene su textura en la lista de la raza, no por la ruta.
// Escrito a partir de las estructuras de CommonLibSSE-NG (MIT). No usa código de Skyrim Together ni de SkyMP.
//
// Papyrus (AesCaras.psc):
//   Int Function CarasDelMotor(Int aiModo) global native
//     1 encender, 0 apagar (vuelve al valor que había), otro solo consultar. Devuelve 1 encendido, 0 apagado, -1 sin ajuste.
//   Int Function PrepararCara(ActorBase akFicha, String asCapas, Int aiAnadir) global native
//     asCapas como en PintarCara: "tipo|argb|ruta;…". aiAnadir 1: las texturas que no están en la lista de la raza se añaden
//     a ella, solo en memoria. Devuelve cuántos tintes ha puesto, -1 sin ficha, -2 su raza no tiene lista de tintes.
// Se llaman desde el hilo del juego (el «update» de SkyrimPlatform). Las listas no se modifican: se crea otra y se cambia el
// puntero, porque el juego puede estar leyéndolas desde el hilo de carga. Por eso las viejas no se liberan (son unos bytes).

#include "carasMotor.h"

#include <SKSE/SKSE.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace std::literals;

namespace
{
	using TintAsset = RE::TESRace::FaceRelatedData::TintAsset;

	constexpr std::size_t kMaxCapas = 64;
	constexpr std::size_t kMaxAnadidas = 256;  // tope de texturas añadidas a las razas en una partida

	std::optional<bool> g_original;  // valor del ajuste antes de tocarlo
	std::size_t g_anadidas = 0;
	std::uint32_t g_avisos = 0;

	struct Capa
	{
		std::uint32_t tipo;
		std::uint32_t argb;
		std::string ruta;
	};

	// Para comparar rutas: minúsculas, barras de Windows y sin «textures\» delante.
	std::string Normal(std::string_view a_ruta)
	{
		std::string r{ a_ruta };
		for (auto& c : r)
			c = c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (r.starts_with("textures\\"))
			r.erase(0, 9);
		return r;
	}

	std::vector<Capa> Leer(std::string_view a_texto)
	{
		std::vector<Capa> capas;
		while (!a_texto.empty() && capas.size() < kMaxCapas) {
			const auto fin = std::min(a_texto.find(';'), a_texto.size());
			const auto trozo = a_texto.substr(0, fin);
			a_texto.remove_prefix(std::min(fin + 1, a_texto.size()));
			const auto a = trozo.find('|');
			const auto b = a == std::string_view::npos ? a : trozo.find('|', a + 1);
			if (b == std::string_view::npos || b + 1 >= trozo.size() || trozo.size() - b > 260)
				continue;
			try {
				capas.push_back({ static_cast<std::uint32_t>(std::stoll(std::string{ trozo.substr(0, a) })),
					static_cast<std::uint32_t>(std::stoll(std::string{ trozo.substr(a + 1, b - a - 1) })),
					std::string{ trozo.substr(b + 1) } });
			} catch (const std::exception&) {
				// número mal escrito: se salta esa capa
			}
		}
		return capas;
	}

	template <class T>
	T* Reservar()
	{
		return static_cast<T*>(RE::calloc(1, sizeof(T)));  // con la memoria del juego, que es quien la podría liberar
	}

	TintAsset* Buscar(const RE::BSTArray<TintAsset*>& a_lista, const std::string& a_ruta)
	{
		for (auto* t : a_lista) {
			if (t && t->texture.file.textureName.c_str() && Normal(t->texture.file.textureName.c_str()) == a_ruta)
				return t;
		}
		return nullptr;
	}

	TintAsset* Anadir(RE::TESRace::FaceRelatedData& a_cara, const Capa& a_capa)
	{
		if (g_anadidas >= kMaxAnadidas)
			return nullptr;
		std::uint32_t indice = 0;
		for (auto* t : *a_cara.tintMasks) {
			if (t)
				indice = std::max<std::uint32_t>(indice, t->texture.index);
		}
		if (++indice > 0xFFFF)
			return nullptr;
		auto* nuevo = Reservar<TintAsset>();
		auto* lista = Reservar<RE::BSTArray<TintAsset*>>();
		if (!nuevo || !lista) {
			if (nuevo)
				RE::free(nuevo);
			if (lista)
				RE::free(lista);
			return nullptr;
		}
		*reinterpret_cast<std::uintptr_t*>(&nuevo->texture.file) = RE::VTABLE_TESTexture[0].address();
		nuevo->texture.file.textureName = a_capa.ruta.c_str();
		nuevo->texture.index = static_cast<std::uint16_t>(indice);
		nuevo->texture.skinTone = static_cast<TintAsset::TintLayer::SkinTone>(a_capa.tipo);
		::new (static_cast<void*>(lista)) RE::BSTArray<TintAsset*>(*a_cara.tintMasks);
		lista->push_back(nuevo);
		a_cara.tintMasks = lista;
		++g_anadidas;
		SKSE::log::info("carasMotor1: «{}» añadida a la lista de la raza con el número {} ({} añadidas)", a_capa.ruta, indice, g_anadidas);
		return nuevo;
	}

	std::int32_t CarasDelMotor(RE::StaticFunctionTag*, std::int32_t a_modo)
	{
		auto* ajustes = RE::INISettingCollection::GetSingleton();
		auto* ajuste = ajustes ? ajustes->GetSetting("bUseFaceGenPreprocessedHeads:General") : nullptr;
		if (!ajuste)
			return -1;
		if (!g_original)
			g_original = ajuste->data.b;
		const bool antes = ajuste->data.b;
		if (a_modo == 1)
			ajuste->data.b = false;
		else if (a_modo == 0)
			ajuste->data.b = *g_original;
		if (ajuste->data.b != antes)
			SKSE::log::info("carasMotor1: caras hechas por el juego {} (al arrancar, el ajuste estaba a {})", ajuste->data.b ? "apagado" : "encendido", *g_original ? 1 : 0);
		return ajuste->data.b ? 0 : 1;
	}

	std::int32_t PrepararCara(RE::StaticFunctionTag*, RE::TESNPC* a_ficha, RE::BSFixedString a_capas, std::int32_t a_anadir)
	{
		if (!a_ficha)
			return -1;
		auto* raza = a_ficha->GetRace();
		auto* cara = raza ? raza->faceRelatedData[a_ficha->GetSex() == RE::SEX::kFemale ? RE::SEXES::kFemale : RE::SEXES::kMale] : nullptr;
		if (!cara || !cara->tintMasks)
			return -2;

		auto* tintes = Reservar<RE::BSTArray<RE::TESNPC::Layer*>>();
		if (!tintes)
			return -1;
		::new (static_cast<void*>(tintes)) RE::BSTArray<RE::TESNPC::Layer*>();
		std::size_t perdidas = 0;
		for (const auto& c : Leer(a_capas.c_str() ? a_capas.c_str() : "")) {
			auto* tinte = Buscar(*cara->tintMasks, Normal(c.ruta));
			if (!tinte && a_anadir == 1)
				tinte = Anadir(*cara, c);
			auto* capa = tinte ? Reservar<RE::TESNPC::Layer>() : nullptr;
			if (!capa) {
				++perdidas;
				if (++g_avisos <= 40)
					SKSE::log::warn("carasMotor1: «{}» no está en la lista de tintes de su raza: no se verá", c.ruta);
				continue;
			}
			const auto fuerza = (c.argb >> 24) & 0xFF;
			capa->tintColor.red = static_cast<std::uint8_t>((c.argb >> 16) & 0xFF);
			capa->tintColor.green = static_cast<std::uint8_t>((c.argb >> 8) & 0xFF);
			capa->tintColor.blue = static_cast<std::uint8_t>(c.argb & 0xFF);
			capa->tintColor.alpha = static_cast<std::uint8_t>(fuerza);
			capa->tintIndex = tinte->texture.index;
			capa->interpolationValue = static_cast<std::uint16_t>(std::lround(fuerza * 100.0 / 255.0));
			tintes->push_back(capa);
		}
		a_ficha->tintLayers = tintes;
		static std::uint32_t fichas = 0;
		if (++fichas <= 40)
			SKSE::log::info("carasMotor1: ficha {:08X} «{}» con {} tintes ({} sin poner){}", a_ficha->GetFormID(), a_ficha->GetFullName(),
				tintes->size(), perdidas, a_ficha->faceNPC ? " · OJO: usa la cara de otra ficha" : "");
		return static_cast<std::int32_t>(tintes->size());
	}
}

void carasMotor1::Registrar(RE::BSScript::IVirtualMachine* a_vm)
{
	a_vm->RegisterFunction("CarasDelMotor"sv, "AesCaras"sv, CarasDelMotor);
	a_vm->RegisterFunction("PrepararCara"sv, "AesCaras"sv, PrepararCara);
}
