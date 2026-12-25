// GamePassives.cpp - see GamePassives.h.
#include "GamePassives.h"

#include <algorithm>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "JsonFile.h"

namespace bp {
namespace {

using json = nlohmann::json;

constexpr size_t kMaxNameBytes = 256;

bool Fail(std::string* error, const std::string& why) {
    if (error) *error = "game passives: " + why;
    return false;
}

// A graph id (1..65535) under `key` of the entry `what`.
bool ReadId(const json& e, const char* key, uint16_t& out, const std::string& what, std::string* error) {
    if (!e.is_object()) return Fail(error, what + " is not an object");
    const auto id = e.find(key);
    if (id == e.end() || !id->is_number_unsigned() || id->get<uint64_t>() == 0 || id->get<uint64_t>() > 0xFFFF)
        return Fail(error, what + " has no " + key + " 1..65535");
    out = static_cast<uint16_t>(id->get<uint64_t>());
    return true;
}

// One {"id", "name"} entry. `what` names it in the error.
bool ReadOption(const json& e, GameOption& out, const std::string& what, std::string* error) {
    if (!ReadId(e, "id", out.id, what, error)) return false;
    const auto name = e.find("name");
    if (name != e.end()) {
        if (!name->is_string()) return Fail(error, what + " " + std::to_string(out.id) + " has a name that is no text");
        out.name = name->get<std::string>();
        if (out.name.size() > kMaxNameBytes) out.name.resize(kMaxNameBytes);
    }
    return true;
}

bool ById(const GameOption& a, const GameOption& b) { return a.id < b.id; }

bool IsStringId(const std::string& s) {
    if (s.empty() || s.size() > kMaxGameStringIdBytes) return false;
    for (const char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

template <class T>
const T* FindById(const std::vector<T>& v, uint16_t id) {
    if (id == 0) return nullptr;
    const auto it = std::lower_bound(v.begin(), v.end(), id, [](const T& x, uint16_t want) { return x.id < want; });
    return it != v.end() && it->id == id ? &*it : nullptr;
}

bool ParseImpl(std::string_view text, GamePassives& out, std::string* error) {
    const json d = json::parse(text.begin(), text.end(), nullptr, false);
    if (d.is_discarded() || !d.is_object()) return Fail(error, "the file is not a JSON object");
    if (const auto meta = d.find("bp_meta"); meta != d.end() && meta->is_object()) {
        const auto v = meta->find("gameVersion");
        if (v != meta->end() && v->is_string()) out.gameVersion = v->get<std::string>();
    }
    std::unordered_set<uint16_t> seen;
    const auto once = [&](uint16_t id) { return seen.insert(id).second; };

    const auto quest = d.find("questPassives");
    if (quest == d.end() || !quest->is_array()) return Fail(error, "no questPassives list");
    if (quest->size() > kMaxGamePassives) return Fail(error, "more than " + std::to_string(kMaxGamePassives) + " quest-reward passives");
    for (const json& e : *quest) {
        QuestPassive q;
        GameOption head;
        if (!ReadOption(e, head, "a quest-reward passive", error)) return false;
        q.id = head.id;
        q.name = std::move(head.name);
        if (!once(q.id)) return Fail(error, "the id " + std::to_string(q.id) + " is listed twice");
        if (const auto opts = e.find("options"); opts != e.end()) {
            if (!opts->is_array() || opts->empty() || opts->size() > kMaxGameOptions)
                return Fail(error, "the options of " + std::to_string(q.id) + " are not a list of 1.." + std::to_string(kMaxGameOptions));
            for (const json& o : *opts) {
                GameOption opt;
                if (!ReadOption(o, opt, "an option of " + std::to_string(q.id), error)) return false;
                if (!once(opt.id)) return Fail(error, "the id " + std::to_string(opt.id) + " is listed twice");
                q.options.push_back(std::move(opt));
            }
            std::sort(q.options.begin(), q.options.end(), ById);
        }
        out.quest.push_back(std::move(q));
    }
    std::sort(out.quest.begin(), out.quest.end(), [](const QuestPassive& a, const QuestPassive& b) { return a.id < b.id; });

    if (const auto alt = d.find("attributeAlternates"); alt != d.end()) {
        if (!alt->is_array() || alt->size() > kMaxGameOptions)
            return Fail(error, "attributeAlternates is not a list of at most " + std::to_string(kMaxGameOptions));
        for (const json& o : *alt) {
            GameOption opt;
            if (!ReadOption(o, opt, "an attribute alternate", error)) return false;
            if (!once(opt.id)) return Fail(error, "the id " + std::to_string(opt.id) + " is listed twice");
            out.attributeAlternates.push_back(std::move(opt));
        }
        std::sort(out.attributeAlternates.begin(), out.attributeAlternates.end(), ById);
    }

    if (const auto choice = d.find("choiceOptions"); choice != d.end()) {
        if (!choice->is_array() || choice->size() > kMaxGameChoiceOptions)
            return Fail(error, "choiceOptions is not a list of at most " + std::to_string(kMaxGameChoiceOptions));
        for (const json& o : *choice) {
            GameOption opt;
            if (!ReadOption(o, opt, "a choice option", error)) return false;
            const auto sid = o.find("stringId");
            if (sid == o.end() || !sid->is_string() || !IsStringId(sid->get_ref<const std::string&>()))
                return Fail(error, "the choice option " + std::to_string(opt.id) + " has no stringId of [A-Za-z0-9_]");
            opt.stringId = sid->get<std::string>();
            if (!once(opt.id)) return Fail(error, "the id " + std::to_string(opt.id) + " is listed twice");
            out.choiceOptions.push_back(std::move(opt));
        }
        std::sort(out.choiceOptions.begin(), out.choiceOptions.end(), ById);
    }

    if (const auto variants = d.find("classVariants"); variants != d.end()) {
        if (!variants->is_array() || variants->size() > kMaxGameClassVariants)
            return Fail(error, "classVariants is not a list of at most " + std::to_string(kMaxGameClassVariants));
        for (const json& o : *variants) {
            ClassVariant v;
            if (!ReadId(o, "id", v.id, "a class variant", error) || !ReadId(o, "node", v.node, "a class variant", error)) return false;
            if (!once(v.id)) return Fail(error, "the id " + std::to_string(v.id) + " is listed twice");
            out.classVariants.push_back(v);
        }
        std::sort(out.classVariants.begin(), out.classVariants.end(), [](const ClassVariant& a, const ClassVariant& b) { return a.id < b.id; });
    }
    return true;
}

} // namespace

const GameOption* QuestPassive::OptionById(uint16_t optionId) const { return FindById(options, optionId); }

const QuestPassive* GamePassives::Quest(uint16_t id) const { return FindById(quest, id); }

const GameOption* GamePassives::AttributeAlternate(uint16_t optionId) const { return FindById(attributeAlternates, optionId); }

const GameOption* GamePassives::ChoiceOption(uint16_t optionId) const { return FindById(choiceOptions, optionId); }

bool ParseGamePassives(std::string_view text, GamePassives& out, std::string* error) {
    out = GamePassives{};
    try {
        if (ParseImpl(text, out, error)) return true;
    } catch (...) {
        Fail(error, "the file could not be read");
    }
    out = GamePassives{};
    return false;
}

bool LoadGamePassivesFile(const std::filesystem::path& path, GamePassives& out, std::string* error) {
    out = GamePassives{};
    try {
        const FileRead f = ReadFileCapped(path, kMaxGamePassivesFileBytes);
        switch (f.status) {
            case FileStatus::Ok: break;
            case FileStatus::Missing: return Fail(error, "the file does not exist: " + PathUtf8(path));
            case FileStatus::TooLarge: return Fail(error, "the file is larger than 1 MiB: " + PathUtf8(path));
            default: return Fail(error, "the file could not be read (" + f.error + "): " + PathUtf8(path));
        }
        return ParseGamePassives(f.bytes, out, error);
    } catch (...) {
        out = GamePassives{};
        return Fail(error, "the file could not be read");
    }
}

} // namespace bp
