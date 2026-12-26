#include "ParticleSystemData.h"

#include "../core/CaptureContentPaths.h"
#include "../core/StrictJson.h"
#include "ParticleBake.h"
#include "ParticleSchema.h"
#include "PrefabDigest.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <exception>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>

#if defined(_WIN32) && !defined(__CYGWIN__)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Luminumbra::Authoring {
using Json = nlohmann::json;
namespace fs = std::filesystem;

const Json& ParticleSystemSchema() {
    static const auto schema = strict_json::ParseStrict(
        {reinterpret_cast<const char*>(kParticleSchema), sizeof(kParticleSchema) - 1}, 64);
    return schema;
}

void to_json(Json& output, const ParticleDiagnostic& diagnostic) {
    output = {{"file", diagnostic.file},
              {"code", diagnostic.code},
              {"severity", ParticleDiagnostic::severity},
              {"pointer", diagnostic.pointer},
              {"message", diagnostic.message},
              {"allowed", diagnostic.allowed}};
}

namespace Detail {

#if !defined(_WIN32) || defined(__CYGWIN__)
class Descriptor {
public:
    explicit Descriptor(int fd)
        : fd_(fd) {
        if (fd < 0)
            throw std::runtime_error("cannot open particle input");
    }
    ~Descriptor() {
        ::close(fd_);
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const {
        return fd_;
    }

private:
    int fd_;
};
#endif

// Only the user-supplied content root may resolve aliases. Descendants are opened one
// component at a time, without following redirects or consulting a target's canonical path.
class ParticleDirectory {
public:
    explicit ParticleDirectory(const fs::path& file)
        : root_(file.parent_path()) {
        if (root_.empty())
            root_ = ".";
    }

    std::string
    read(const fs::path& relative, std::size_t limit, std::size_t* remaining = nullptr) {
        if (relative.empty() || relative.has_root_path() || relative.filename().empty() ||
            relative.native().size() > 32767 || root_.native().size() > 32767 ||
            relative.native().find(fs::path::value_type{}) != fs::path::string_type::npos ||
            root_.native().find(fs::path::value_type{}) != fs::path::string_type::npos)
            throw std::domain_error("invalid particle path");

        const auto charge = [&](std::uint64_t size, const ParticleFileId& id) {
            if (std::find(inputs.begin(), inputs.end(), id) != inputs.end())
                throw std::invalid_argument("repeated particle input");
            if (size > limit || (remaining && size > *remaining))
                throw std::length_error("input exceeds byte budget");
            if (remaining)
                *remaining -= static_cast<std::size_t>(size);
            inputs.push_back(id);
        };

        const auto folders = relative.parent_path();
        const auto leaf = relative.filename();
        if (leaf == "." || leaf == "..")
            throw std::domain_error("invalid particle filename");
#if defined(_WIN32) && !defined(__CYGWIN__)
        using Input = Filesystem::VerifiedFileInput;
        const auto is_reparse = [](const fs::path& target) {
            std::error_code error;
            const auto native = Filesystem::NativeFilePath(target, error);
            if (error)
                return false;
            const DWORD attributes = GetFileAttributesW(native.c_str());
            return attributes != INVALID_FILE_ATTRIBUTES &&
                   (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        };
        if (!handle_)
            handle_ =
                std::make_unique<Input>(Filesystem::CanonicalPath(root_), Input::Kind::Directory);
        const Input* parent = handle_.get();
        // Keep every no-delete-sharing handle alive through the leaf read. Each directory
        // open rejects reparse points before it can become a parent of the next component.
        std::vector<std::unique_ptr<Input>> pinned;
        for (const auto& part : folders) {
            if (part == "." || part == "..")
                throw std::domain_error("invalid texture folder");
            const auto child = parent->resolved_path() / part;
            try {
                pinned.push_back(std::make_unique<Input>(child, Input::Kind::Directory));
            } catch (const std::exception&) {
                if (is_reparse(child))
                    throw std::domain_error("redirected texture folder");
                throw;
            }
            parent = pinned.back().get();
            if (parent->resolved_path().native() != child.native())
                throw std::domain_error("incorrect texture folder spelling");
        }
        std::optional<Input> opened;
        try {
            opened.emplace(*parent, leaf);
        } catch (const std::exception&) {
            if (is_reparse(parent->resolved_path() / leaf))
                throw std::domain_error("redirected texture path");
            throw;
        }
        Input& input = *opened;
        if (remaining &&
            input.resolved_path().native() != (parent->resolved_path() / leaf).native())
            throw std::domain_error("incorrect texture filename spelling");
        charge(input.size(), input.identity());
        std::string result;
        result.reserve(static_cast<std::size_t>(input.size()));
        std::array<char, 65536> buffer{};
        while (const auto count = input.read(buffer)) {
            if (count > input.size() - result.size())
                throw std::runtime_error("input grew");
            result.append(buffer.data(), count);
        }
        if (result.size() != input.size())
            throw std::runtime_error("short read");
#else
        constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        if (!handle_)
            handle_.emplace(::open(root_.c_str(), directory_flags));
        int parent = handle_->get();
        std::optional<Descriptor> folder;
        for (const auto& part : folders) {
            if (part == "." || part == "..")
                throw std::domain_error("invalid texture folder");
            const int child = ::openat(parent, part.c_str(), directory_flags | O_NOFOLLOW);
            if (child < 0) {
                const int open_error = errno;
                struct stat entry {};
                if (open_error == ELOOP ||
                    (open_error == ENOTDIR &&
                     ::fstatat(parent, part.c_str(), &entry, AT_SYMLINK_NOFOLLOW) == 0 &&
                     S_ISLNK(entry.st_mode)))
                    throw std::domain_error("redirected texture folder");
                throw std::runtime_error("cannot open texture folder");
            }
            folder.emplace(child);
            parent = folder->get();
        }
        const int fd =
            ::openat(parent, leaf.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) {
            if (errno == ELOOP)
                throw std::domain_error("redirected texture path");
            throw std::runtime_error("cannot open particle input");
        }
        const Descriptor input(fd);
        struct stat info {};
        if (::fstat(input.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0)
            throw std::runtime_error("invalid particle input");
        const auto size = static_cast<std::uint64_t>(info.st_size);
        charge(
            size,
            {static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino), 0});
        std::string result(static_cast<std::size_t>(size), '\0');
        std::size_t offset = 0;
        for (;;) {
            char extra{};
            const bool done = offset == result.size();
            const auto count = ::read(input.get(),
                                      done ? &extra : result.data() + offset,
                                      done ? 1 : result.size() - offset);
            if (count < 0 && errno == EINTR)
                continue;
            if (done && count == 0)
                break;
            if (count <= 0 || done)
                throw std::runtime_error("particle read failed or input changed size");
            offset += static_cast<std::size_t>(count);
        }
#endif
        return result;
    }

    std::vector<ParticleFileId> inputs;

private:
    fs::path root_;
#if defined(_WIN32) && !defined(__CYGWIN__)
    std::unique_ptr<Filesystem::VerifiedFileInput> handle_;
#else
    std::optional<Descriptor> handle_;
#endif
};

ParticleReader::ParticleReader(const fs::path& file)
    : file_(file)
    , directory_(std::make_unique<ParticleDirectory>(file)) {}
ParticleReader::~ParticleReader() = default;
} // namespace Detail

namespace {

const std::string& Text(const Json& value) {
    return value.get_ref<const std::string&>();
}

std::string Child(const std::string& path, const std::string& key) {
    std::string result = path + "/";
    for (const char c : key) {
        if (c == '~')
            result += "~0";
        else if (c == '/')
            result += "~1";
        else
            result += c;
    }
    return result;
}

const Json& Resolve(const Json& rule) {
    if (!rule.contains("$ref"))
        return rule;
    return ParticleSystemSchema().at("$defs").at(Text(rule.at("$ref")).substr(8));
}

std::string Bounds(const Json& rule, const char* low, const char* high) {
    return rule.at(low).dump() + ".." + rule.at(high).dump();
}

std::string Allowed(const Json& entry) {
    const auto& rule = Resolve(entry);
    if (rule.contains("x-parameter") || rule.contains("x-input-curve")) {
        auto allowed = Allowed(rule.at("anyOf").front());
        if (rule.contains("x-parameter"))
            allowed += " or $name (" + Text(rule.at("x-parameter")) + ")";
        if (rule.contains("x-input-curve"))
            allowed += " or a curve over a normalized float input";
        return allowed;
    }
    if (rule.contains("const"))
        return rule.at("const").dump();
    if (rule.contains("enum"))
        return rule.at("enum").dump();
    if (rule.contains("pattern"))
        return Text(rule.at("pattern")) + ", max " + rule.at("maxLength").dump();
    const auto& type = Text(rule.at("type"));
    if (rule.contains("minimum"))
        return type + " " + Bounds(rule, "minimum", "maximum");
    if (rule.contains("minItems"))
        return type + " length " + Bounds(rule, "minItems", "maxItems");
    return type;
}

bool Letter(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool NameCharacter(char c) {
    return Letter(c) || c == '-' || (c >= '0' && c <= '9');
}

// Dispatch on the actual pattern so a schema edit cannot silently select an old scanner.
bool Matches(const Json& rule, std::string_view text) {
    if (text.empty() || text.size() > rule.at("maxLength").get<std::size_t>())
        return false;
    const auto& pattern = Text(rule.at("pattern"));
    if (pattern == "^[0-9a-f]{64}$")
        return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == text.npos;
    if (pattern == R"(^([A-Za-z0-9_-]+/)*[A-Za-z0-9_-]+(\.[A-Za-z0-9_-]+)*\.ktx2$)") {
        if (!text.ends_with(".ktx2"))
            return false;
        text.remove_suffix(5);
        bool in_word = false;
        bool extension = false;
        for (const auto c : text) {
            if (NameCharacter(c)) {
                in_word = true;
            } else if (in_word && (c == '.' || (c == '/' && !extension))) {
                extension = c == '.';
                in_word = false;
            } else {
                return false;
            }
        }
        return in_word;
    }
    if (pattern == R"(^\$[a-zA-Z_][a-zA-Z0-9_-]*$)") {
        if (!text.starts_with('$'))
            return false;
        text.remove_prefix(1);
    } else if (pattern != "^[a-zA-Z_][a-zA-Z0-9_-]*$") {
        throw std::logic_error("unknown particle schema pattern");
    }
    return !text.empty() && Letter(text.front()) &&
           std::all_of(text.begin(), text.end(), NameCharacter);
}

bool Contains(const Json& array, const Json& value) {
    return std::find(array.begin(), array.end(), value) != array.end();
}

struct Binding {
    std::string pointer;
    std::string name;
    // A curve input always takes a float in [0,1], independent of the output units.
    const Json* rule;
};

struct Edge {
    std::string target;
    std::string pointer;
};

// Interpret the closed subset of JSON Schema used by the published table. Semantic checks
// run on intact subtrees, so one bad module does not hide errors in other emitters or assets.
class Validation {
public:
    Validation(const fs::path& file, std::vector<ParticleDiagnostic>& errors)
        : file_(Filesystem::GenericUtf8PathString(file))
        , errors_(errors) {}

    void check(Json& source, Detail::ParticleDirectory& directory, ParticleChecksums checksums);

    // Defer insertion until after formatting and digest input have been captured.
    void applyDefaults(Json& definition) const {
        for (const auto& [path, value] : defaults_)
            definition[Json::json_pointer(path)] = *value;
    }

private:
    void error(const std::string& path,
               const std::string& code,
               const std::string& message,
               const std::string& allowed) {
        if (!full())
            errors_.push_back({file_, code, path, message, allowed});
    }

    bool full() const {
        return errors_.size() >= kParticleDiagnosticLimit;
    }

    bool valid(const std::string& path) const {
        return admitted_.contains(path);
    }

    template<class Document, class Visit>
    void rows(Document& source, const std::string& name, Visit visit) {
        if (!source.contains(name) || !source.at(name).is_array())
            return;
        auto& entries = source.at(name);
        const auto& rule = ParticleSystemSchema().at("properties").at(name);
        if (entries.size() > rule.at("maxItems").get<std::size_t>())
            return;
        for (std::size_t i = 0; i < entries.size() && !full(); ++i) {
            const auto path = "/" + name + "/" + std::to_string(i);
            if (valid(path))
                visit(entries.at(i), path);
        }
    }

    void field(const Json& value, const Json& rule, const std::string& path);
    void object(const Json& value, const Json& rule, const std::string& path);
    void array(const Json& value, const Json& rule, const std::string& path);
    const Json* variant(const Json& value, const Json& rule, const std::string& path);
    void parameters(const Json& source);
    void selection(const Json& value, const std::string& path, const std::string& name);
    void textures(Json& source, Detail::ParticleDirectory& directory, ParticleChecksums checksums);
    void flipbooks(const Json& source);
    void emitters(const Json& source);
    void event(const Json& value, const std::string& path, const std::string& parent);
    void graph();

    std::string file_;
    std::vector<ParticleDiagnostic>& errors_;
    std::set<std::string> admitted_;
    std::set<std::string> ids_;
    std::vector<std::pair<std::string, const Json*>> defaults_;
    std::vector<Binding> bindings_;
    bool parameters_valid_ = true;
    std::map<std::string, std::set<std::string>> enums_;
    std::map<std::string, const Json*> textures_;
    std::set<std::string> books_;
    std::map<std::string, const Json*> emitters_;
    std::map<std::string, std::vector<Edge>> children_;
};

const Json* Validation::variant(const Json& value, const Json& rule, const std::string& path) {
    std::vector<const Json*> choices;
    for (const auto& branch : rule.at("oneOf"))
        choices.push_back(&Resolve(branch));

    for (const auto& key : rule.at("x-discriminator")) {
        const auto& name = Text(key);
        if (!choices.front()->at("properties").contains(name))
            continue;
        std::set<std::string> allowed;
        std::erase_if(choices, [&](const Json* branch) {
            const auto& tag = branch->at("properties").at(name).at("const");
            allowed.insert(Text(tag));
            return !value.contains(name) || value.at(name) != tag;
        });
        if (choices.empty()) {
            if (value.contains(name) && !value.at(name).is_string()) {
                error(Child(path, name), "type", "Expected a string", Json(allowed).dump());
                return nullptr;
            }
            error(Child(path, name),
                  name == "op" ? "unknown_module" : "invalid_choice",
                  "Missing or unsupported " + name,
                  Json(allowed).dump());
            return nullptr;
        }
        if (choices.size() == 1)
            return choices.front();
    }
    throw std::logic_error("ambiguous particle schema alternatives");
}

void Validation::field(const Json& value, const Json& entry, const std::string& path) {
    if (full())
        return;
    const auto before = errors_.size();
    const Json* rule = &Resolve(entry);
    const Json* binding = nullptr;
    if (rule->contains("x-input-curve") && value.is_object()) {
        rule = &Resolve(rule->at("anyOf").back());
    } else if (rule->contains("x-parameter") || rule->contains("x-input-curve")) {
        const auto& choices = rule->at("anyOf");
        if (value.is_string() && rule->contains("x-parameter")) {
            binding = rule;
            rule = &Resolve(choices.at(1));
        } else {
            rule = &choices.at(0);
        }
    }

    const auto& type = Text(rule->at("type"));
    const bool integer =
        value.is_number_integer() ||
        (value.is_number_float() && std::trunc(value.get<double>()) == value.get<double>());
    const bool constant_type = (type == "string" && value.is_string()) ||
                               (type == "integer" && integer) ||
                               (type == "boolean" && value.is_boolean());
    if (rule->contains("const") && value != rule->at("const") &&
        (path == "/schema" || constant_type)) {
        error(path,
              path == "/schema" ? "unsupported_version" : "invalid_constant",
              path == "/schema" ? "Unsupported particle format" : "Expected a fixed value",
              rule->at("const").dump());
    } else if (type == "object" && value.is_object()) {
        if (rule->contains("oneOf"))
            rule = variant(value, *rule, path);
        if (rule != nullptr)
            object(value, *rule, path);
    } else if (type == "array" && value.is_array()) {
        array(value, *rule, path);
    } else if (type == "string" && value.is_string()) {
        const auto& text = Text(value);
        if (rule->contains("pattern") && !Matches(*rule, text)) {
            error(path, "invalid_string", "Invalid spelling or length", Allowed(*rule));
        } else if (rule->contains("enum") && !Contains(rule->at("enum"), value)) {
            error(path, "invalid_choice", "Unsupported value", rule->at("enum").dump());
        } else if (entry.value("x-identity", false) && !ids_.insert(text).second) {
            error(path, "duplicate_id", "Repeated id", "unique id across the file");
        }
    } else if ((type == "number" && value.is_number()) || (type == "integer" && integer)) {
        const double number = value.get<double>();
        if (rule->contains("minimum") &&
            (!std::isfinite(number) || number < rule->at("minimum").get<double>() ||
             number > rule->at("maximum").get<double>())) {
            error(path, "range", "Outside allowed range", Bounds(*rule, "minimum", "maximum"));
        }
    } else if (type != "boolean" || !value.is_boolean()) {
        error(path, "type", "Wrong JSON type", Allowed(entry));
    }
    if (errors_.size() == before) {
        // Cross-field checks consult only objects and a few top-level properties.
        if (value.is_object() || path == "/schema" || path == "/max_particles")
            admitted_.insert(path);
        if (binding || entry.value("x-normalized-input", false))
            bindings_.push_back({path, Text(value).substr(1), binding});
    }
}

void Validation::object(const Json& value, const Json& rule, const std::string& path) {
    if (rule.contains("x-maxBytes") && !rule.contains("properties")) {
        if (value.dump().size() > rule.at("x-maxBytes").get<std::size_t>())
            error(path, "size", "Editor object too large", rule.at("x-maxBytes").dump() + " bytes");
        return;
    }
    if (rule.contains("maxProperties")) {
        const auto limit = rule.at("maxProperties").get<std::size_t>();
        if (value.size() > limit) {
            error(path, "capacity", "Too many parameters", "0.." + std::to_string(limit));
            return;
        }
        const auto& names = Resolve(rule.at("propertyNames"));
        for (const auto& [name, member] : value.items()) {
            const auto child = Child(path, name);
            if (!Matches(names, name))
                error(child, "invalid_string", "Invalid parameter name", Allowed(names));
            else
                field(member, rule.at("additionalProperties"), child);
        }
        return;
    }

    const auto& properties = rule.at("properties");
    // Keep the format refusal visible even if the new vocabulary fills the diagnostic budget.
    if (path.empty() && value.contains("schema")) {
        field(value.at("schema"), properties.at("schema"), "/schema");
        if (!valid("/schema"))
            return;
    }
    for (const auto& [key, property] : properties.items()) {
        if (!value.contains(key) && property.contains("default"))
            defaults_.emplace_back(Child(path, key), &property.at("default"));
    }
    for (const auto& key : rule.at("required")) {
        if (!value.contains(Text(key)))
            error(Child(path, Text(key)),
                  "required",
                  "Missing field",
                  Allowed(properties.at(Text(key))));
    }
    if (rule.contains("anyOf")) {
        Json alternatives = Json::array();
        bool found = false;
        for (const auto& option : rule.at("anyOf")) {
            const auto& key = option.at("required").front();
            alternatives.push_back(key);
            found = found || value.contains(Text(key));
        }
        if (!found)
            error(path, "required", "Supply at least one curve", alternatives.dump());
    }
    for (const auto& [name, member] : value.items()) {
        if (full())
            break;
        if (path.empty() && name == "schema")
            continue;
        const auto child = Child(path, name);
        if (properties.contains(name)) {
            field(member, properties.at(name), child);
        } else {
            Json allowed = Json::array();
            for (auto it = properties.begin(); it != properties.end(); ++it)
                allowed.push_back(it.key());
            error(child, "unknown_field", "Unexpected field", allowed.dump());
        }
    }
}

void Validation::array(const Json& value, const Json& rule, const std::string& path) {
    const auto minimum = rule.at("minItems").get<std::size_t>();
    const auto maximum = rule.at("maxItems").get<std::size_t>();
    if (value.size() < minimum || value.size() > maximum) {
        error(path, "capacity", "Wrong array length", Bounds(rule, "minItems", "maxItems"));
        return;
    }
    const auto before = errors_.size();
    std::set<std::string> seen;
    for (std::size_t i = 0; i < value.size() && !full(); ++i) {
        const auto child = path + "/" + std::to_string(i);
        const auto& item = value.at(i);
        const auto& item_rule =
            rule.contains("items") ? rule.at("items") : rule.at("prefixItems").at(i);
        field(item, item_rule, child);
        if (rule.value("uniqueItems", false) && item.is_string() && !seen.insert(Text(item)).second)
            error(child, "duplicate_value", "Repeated name", "distinct values");
    }
    if (before != errors_.size())
        return;
    if (rule.value("x-ordered", false) && value.front() > value.back())
        error(path + "/1", "range_order", "Reversed interval", "maximum >= minimum");
    if (rule.contains("x-interpolation")) {
        double previous = -1;
        for (std::size_t i = 0; i < value.size(); ++i) {
            const double age = value.at(i).front().get<double>();
            if ((i == 0 && age != 0) || (i + 1 == value.size() && age != 1) || age <= previous)
                error(path + "/" + std::to_string(i) + "/0",
                      "curve_age",
                      "Invalid curve age",
                      "strictly increasing from 0 to 1");
            previous = age;
        }
    }
}

void Validation::parameters(const Json& source) {
    parameters_valid_ = !source.contains("parameters") || valid("/parameters");
    std::map<std::string, const Json*> declarations;
    if (source.contains("parameters") && source.at("parameters").is_object()) {
        const auto& rule = ParticleSystemSchema().at("properties").at("parameters");
        if (source.at("parameters").size() > rule.at("maxProperties").get<std::size_t>())
            return;
        for (const auto& [name, parameter] : source.at("parameters").items()) {
            const auto path = Child("/parameters", name);
            if (!valid(path))
                continue;
            declarations.emplace(name, &parameter);
            const auto& initial = parameter.at("default");
            if (parameter.at("type") == "float") {
                const auto& range = parameter.at("range");
                if (initial < range.front() || initial > range.back())
                    error(path + "/default", "range", "Default outside range", range.dump());
            } else if (parameter.at("type") == "enum") {
                const auto& values = parameter.at("values");
                if (!Contains(values, initial))
                    error(path + "/default", "invalid_choice", "Unknown default", values.dump());
                enums_[name] = values.get<std::set<std::string>>();
            }
        }
    }
    if (!parameters_valid_)
        return;
    for (const auto& binding : bindings_) {
        const auto parameter = declarations.find(binding.name);
        const auto type =
            binding.rule ? Text(binding.rule->at("x-parameter")) : std::string("float");
        if (parameter == declarations.end() || parameter->second->at("type") != type) {
            error(binding.pointer, "parameter", "Missing or wrong parameter", "declared " + type);
        } else if (type == "float") {
            const auto& range = parameter->second->at("range");
            const auto* literal = binding.rule ? &binding.rule->at("anyOf").front() : nullptr;
            if (range.front() < (literal ? literal->at("minimum").get<double>() : 0.0) ||
                range.back() > (literal ? literal->at("maximum").get<double>() : 1.0))
                error(binding.pointer,
                      "parameter_range",
                      "Parameter range exceeds field limits",
                      literal ? Bounds(*literal, "minimum", "maximum") : "0..1");
        }
    }
}

void Validation::selection(const Json& value, const std::string& path, const std::string& name) {
    if (!parameters_valid_)
        return;
    const auto& choices = enums_[name];
    if (!choices.contains(Text(value)))
        error(path,
              name,
              "Unknown " + name,
              choices.empty() ? "declare parameters." + name + " as enum" : Json(choices).dump());
}

void Validation::flipbooks(const Json& source) {
    rows(source, "flipbooks", [&](const Json& book, const std::string& path) {
        books_.insert(Text(book.at("id")));
        const Json* color = nullptr;
        for (const auto key : {"texture", "flow_texture"}) {
            if (!book.contains(key))
                continue;
            const auto found = textures_.find(Text(book.at(key)));
            if (found == textures_.end()) {
                error(path + "/" + key, "reference", "Unknown texture", "declared texture id");
                continue;
            }
            const auto& texture = *found->second;
            const bool flow = std::string_view(key) == "flow_texture";
            if ((texture.at("channels") == "forward_rg_backward_ba") != flow)
                error(path + "/" + key,
                      "channels",
                      "Texture channels do not match use",
                      flow ? "forward_rg_backward_ba" : "emission or density with opacity");
            if (texture.at("layers") != book.at("frames"))
                error(path + "/frames",
                      "dimensions",
                      "Expected one layer per frame",
                      texture.at("layers").dump());
            if (flow && color && color->at("size") != texture.at("size"))
                error(path + "/flow_texture",
                      "dimensions",
                      "Flow size must match color",
                      color->at("size").dump());
            if (!flow)
                color = &texture;
        }
    });
}

void Validation::event(const Json& value, const std::string& path, const std::string& parent) {
    const auto& target = Text(value.at("emit"));
    const auto found = emitters_.find(target);
    if (found == emitters_.end()) {
        error(path + "/emit", "reference", "Unknown child emitter", "declared emitter id");
        return;
    }
    const auto& child = *found->second;
    const auto& spawn = child.at("modules").front();
    if (spawn.value("mode", "") != "event" && !spawn.value("accept_events", false))
        error(path + "/emit",
              "event_target",
              "Child must accept events",
              "event spawn or rate with accept_events");
    if (value.at("count") > child.at("max_particles"))
        error(path + "/count",
              "capacity",
              "Child burst too large",
              "1.." + child.at("max_particles").dump());
    children_[parent].push_back({target, path + "/emit"});
}

// Memoise the longest path from each emitter. A shared child can be reached at several depths.
void Validation::graph() {
    const auto limit = ParticleSystemSchema().at("x-maxChildDepth").get<int>();
    std::map<std::string, int> heights;
    const auto visit = [&](const auto& walk, const std::string& id) -> int {
        if (heights.contains(id))
            return heights.at(id);
        heights[id] = -1;
        int height = 0;
        for (const auto& edge : children_[id]) {
            const int child = walk(walk, edge.target);
            if (child < 0) {
                error(edge.pointer, "cycle", "Recursive child event", "acyclic graph");
                continue;
            }
            if (child >= limit)
                error(edge.pointer,
                      "depth",
                      "Too many child generations",
                      "0.." + std::to_string(limit));
            height = std::max(height, child + 1);
        }
        heights[id] = height;
        return height;
    };
    for (const auto& entry : emitters_)
        visit(visit, entry.first);
    // The empty name cannot be an emitter ID. It owns every system-level transition.
    visit(visit, "");
}

void Validation::emitters(const Json& source) {
    std::uint32_t total = 0;
    rows(source, "emitters", [&](const Json& emitter, const std::string&) {
        emitters_.emplace(Text(emitter.at("id")), &emitter);
        total += emitter.at("max_particles").get<std::uint32_t>();
    });
    if (valid("/max_particles") && total > source.at("max_particles").get<std::uint32_t>())
        error("/max_particles",
              "capacity",
              "Emitter budgets exceed system capacity",
              "at least " + std::to_string(total) + " particles");

    rows(source, "emitters", [&](const Json& emitter, const std::string& path) {
        const auto& modules = emitter.at("modules");
        const auto& id = Text(emitter.at("id"));
        if (modules.front().at("op") != "spawn" || modules.back().at("op") != "render")
            error(path + "/modules",
                  "module_order",
                  "Invalid emitter endpoints",
                  "spawn first, render last");
        for (std::size_t i = 0; i < modules.size(); ++i) {
            const auto& module = modules.at(i);
            const auto at = path + "/modules/" + std::to_string(i);
            const auto& op = Text(module.at("op"));
            if ((op == "spawn" && i != 0) || (op == "render" && i + 1 != modules.size()))
                error(at + "/op", "module_order", "Unexpected module", "one spawn and one render");
            if (op == "spawn" && module.contains("count") &&
                module.at("count") > emitter.at("max_particles"))
                error(at + "/count",
                      "capacity",
                      "Spawn exceeds emitter capacity",
                      "1.." + emitter.at("max_particles").dump());
            if (op == "event")
                event(module, at, id);
            if (op == "velocity") {
                const auto direction = module.at("direction").get<std::array<double, 3>>();
                const auto& minimum = ParticleSystemSchema().at("x-minDirectionLength");
                if (std::hypot(direction.at(0), direction.at(1), direction.at(2)) <
                    minimum.get<double>())
                    error(at + "/direction",
                          "direction",
                          "Direction too short",
                          "length >= " + minimum.dump());
            }
            if (module.contains("flipbook") && !books_.contains(Text(module.at("flipbook"))))
                error(at + "/flipbook", "reference", "Unknown flipbook", "declared flipbook id");
        }
    });
    rows(source, "events", [&](const Json& value, const std::string& path) {
        selection(value.at("from"), path + "/from", "phase");
        selection(value.at("to"), path + "/to", "phase");
        if (value.at("from") == value.at("to"))
            error(path + "/to", "phase", "Unchanged phase", "different from source phase");
        event(value, path, {});
    });
    for (const auto section : {"emitters", "attachments"}) {
        rows(source, section, [&](const Json& row, const std::string& path) {
            for (const std::string name : {"phase", "look"}) {
                const auto key = "enabled_" + name + "s";
                if (!row.contains(key))
                    continue;
                const auto& enabled = row.at(key);
                for (std::size_t i = 0; i < enabled.size(); ++i)
                    selection(enabled.at(i), path + "/" + key + "/" + std::to_string(i), name);
            }
        });
    }
    graph();
}

struct TextureShape {
    std::uint64_t width;
    std::uint64_t height;
    std::uint64_t layers;
};

// Only uncompressed linear RGBA8 2D images and arrays are part of the effect format.
// Check the complete index before using a level offset, including the high 32 bits.
std::optional<TextureShape> MipChain(std::span<const std::uint8_t> bytes) {
    constexpr auto magic = std::to_array<std::uint8_t>(
        {0xab, 0x4b, 0x54, 0x58, 0x20, 0x32, 0x30, 0xbb, 0x0d, 0x0a, 0x1a, 0x0a});
    if (bytes.size() < 80 || !std::equal(magic.begin(), magic.end(), bytes.begin()))
        return std::nullopt;

    const auto word = [&](std::size_t offset, std::size_t count = 4) {
        std::uint64_t result = 0;
        for (std::size_t i = 0; i < count; ++i)
            result |= static_cast<std::uint64_t>(bytes[offset + i]) << (8 * i);
        return result;
    };
    const auto width = word(20);
    const auto height = word(24);
    const auto layers = std::max<std::uint64_t>(1, word(32));
    const auto levels = word(40);
    if (word(12) != 37 || word(16) != 1 || word(28) != 0 || word(36) != 1 || word(44) != 0 ||
        width == 0 || height == 0 || width > bytes.size() / 4 / layers / height ||
        levels != static_cast<std::uint64_t>(std::bit_width(std::max(width, height))) ||
        word(64, 8) != 0 || word(72, 8) != 0)
        return std::nullopt;

    std::uint64_t end = 80 + 24 * levels;
    const auto section = [&](std::uint64_t offset, std::uint64_t length) {
        if (offset != end || offset > bytes.size() || length > bytes.size() - offset)
            return false;
        end = offset + length;
        return true;
    };
    // One Khronos basic RGBSDA descriptor, straight linear RGBA8 UNORM. Every section
    // is already a multiple of four bytes, so no inter-section padding is needed.
    if (word(52) != 92 || !section(word(48), 92))
        return std::nullopt;
    const auto dfd = static_cast<std::size_t>(word(48));
    if (word(dfd) != 92 || word(dfd + 4) != 0 || word(dfd + 8, 2) != 2 || word(dfd + 10, 2) != 88 ||
        word(dfd + 12, 1) != 1 || word(dfd + 13, 1) > 1 || word(dfd + 14, 1) != 1 ||
        word(dfd + 15, 1) != 0 || word(dfd + 16) != 0 || word(dfd + 20, 8) != 4)
        return std::nullopt;
    for (std::size_t channel = 0; channel < 4; ++channel) {
        const auto sample = dfd + 28 + 16 * channel;
        if (word(sample, 2) != 8 * channel || word(sample + 2, 1) != 7 ||
            word(sample + 3, 1) != (channel == 3 ? 15 : channel) || word(sample + 4, 8) != 0 ||
            word(sample + 12) != 255)
            return std::nullopt;
    }
    if (word(60) == 0 ? word(56) != 0 : !section(word(56), word(60)))
        return std::nullopt;
    // Skip key/value payloads only after checking each entry length, key and zero padding.
    for (std::size_t pos = static_cast<std::size_t>(word(56)); pos && pos < end;) {
        if (end - pos < 4)
            return std::nullopt;
        const auto length = static_cast<std::size_t>(word(pos));
        pos += 4;
        if (length < 2 || length > end - pos || bytes[pos] == 0)
            return std::nullopt;
        const auto entry = bytes.subspan(pos, length);
        if (std::find(entry.begin(), entry.end(), 0) == entry.end())
            return std::nullopt;
        pos += length;
        while (pos % 4 != 0) {
            if (pos == end || bytes[pos] != 0)
                return std::nullopt;
            ++pos;
        }
    }
    for (auto level = levels; level > 0; --level) {
        const auto shift = level - 1;
        const auto at = static_cast<std::size_t>(80 + 24 * shift);
        const auto size = std::max<std::uint64_t>(1, width >> shift) *
                          std::max<std::uint64_t>(1, height >> shift) * layers * 4;
        if (word(at + 8, 8) != size || word(at + 16, 8) != size || !section(word(at, 8), size))
            return std::nullopt;
    }
    if (end != bytes.size())
        return std::nullopt;
    return TextureShape{width, height, layers};
}

void Validation::textures(Json& source,
                          Detail::ParticleDirectory& directory,
                          ParticleChecksums checksums) {
    const auto& rule = ParticleSystemSchema().at("$defs").at("texture");
    const auto limit = rule.at("x-maxFileBytes").get<std::size_t>();
    // 36 MiB pixel budget plus 4 KiB of KTX2 headers and metadata per texture (up to 16).
    std::size_t remaining = ParticleSystemSchema().at("x-maxTotalTextureBytes").get<std::size_t>();
    std::set<std::string> paths;
    rows(source, "textures", [&](Json& texture, const std::string& path) {
        textures_.emplace(Text(texture.at("id")), &texture);
        const auto& relative = Text(texture.at("path"));
        if (!paths.insert(relative).second) {
            error(path + "/path", "duplicate_value", "Repeated texture path", "distinct paths");
            return;
        }
        std::string storage;
        try {
            storage = directory.read(relative, limit, &remaining);
        } catch (const std::length_error&) {
            error(path + "/path",
                  "size",
                  "Texture exceeds file or effect byte budget",
                  "at most " + std::to_string(std::min(limit, remaining)) + " bytes");
            return;
        } catch (const std::invalid_argument&) {
            error(path + "/path", "duplicate_value", "Repeated input file", "distinct files");
            return;
        } catch (const std::domain_error&) {
            error(path + "/path",
                  "path",
                  "Invalid or redirected texture path",
                  "exact spelling under the effect folder without links");
            return;
        } catch (const std::exception&) {
            error(path + "/path",
                  "asset_io",
                  "Cannot open texture",
                  "readable regular file inside effect folder");
            return;
        }
        const std::span bytes(reinterpret_cast<const std::uint8_t*>(storage.data()),
                              storage.size());
        const auto digest = Detail::Sha256(bytes);
        if (checksums == ParticleChecksums::Refresh)
            texture.at("sha256") = digest;
        else if (texture.at("sha256") != digest)
            error(path + "/sha256", "checksum", "Texture checksum mismatch", digest);
        const auto image = MipChain(bytes);
        if (!image) {
            error(path + "/path",
                  "texture",
                  "Invalid texture",
                  "uncompressed linear RGBA8 KTX2 with complete mip chain");
            return;
        }
        const auto size = Json::array({image->width, image->height});
        if (texture.at("size") != size)
            error(path + "/size", "dimensions", "Unexpected texture size", size.dump());
        if (texture.at("layers") != image->layers)
            error(path + "/layers",
                  "dimensions",
                  "Unexpected layer count",
                  std::to_string(image->layers));
    });
}

void Validation::check(Json& source,
                       Detail::ParticleDirectory& directory,
                       ParticleChecksums checksums) {
    const auto& schema = ParticleSystemSchema();
    const auto limit = schema.at("properties").at("textures").at("maxItems").get<std::size_t>();
    if (checksums == ParticleChecksums::Refresh && source.contains("textures") &&
        source.at("textures").is_array() && source.at("textures").size() <= limit) {
        for (auto& texture : source.at("textures")) {
            if (texture.is_object() &&
                (!texture.contains("sha256") || texture.at("sha256").is_string()))
                texture["sha256"] = std::string(64, '0');
        }
    }
    field(source, schema, "");
    if (full() || !valid("/schema"))
        return;
    parameters(source);
    textures(source, directory, checksums);
    flipbooks(source);
    emitters(source);
}

void NormalizeNumbers(Json& value) {
    if (value.is_structured()) {
        for (auto& child : value)
            NormalizeNumbers(child);
    } else if (value.is_number_float()) {
        const auto number = value.get<double>();
        if (std::abs(number) <= 9007199254740991.0 && std::trunc(number) == number)
            value = static_cast<std::int64_t>(number);
    }
}

ParticleCurve Curve(const std::string& field, const Json& points, std::string input = {}) {
    ParticleCurve curve{field, points.front().back().is_array() ? 3u : 1u, {}, std::move(input)};
    for (const auto& point : points) {
        ParticleKey key{point.front().get<double>(), {}};
        if (curve.components == 3)
            key.value = point.back().get<std::array<double, 3>>();
        else
            key.value.front() = point.back().get<double>();
        curve.keys.push_back(key);
    }
    return curve;
}

// Formatting inserts one newline per child and before the closing delimiter, two
// spaces per level and one space after each colon. Count these before materializing
// a potentially much larger indented string.
std::size_t IndentBytes(const Json& value, std::size_t indent = 0) {
    if (!value.is_structured() || value.empty())
        return 0;
    std::size_t extra = 1 + indent + value.size() * (indent + 3 + (value.is_object() ? 1 : 0));
    for (const auto& child : value)
        extra += IndentBytes(child, indent + 2);
    return extra;
}

} // namespace

std::array<double, 3> ParticleCurve::sample(double age) const {
    if (keys.empty())
        return {};
    const auto before = [](double t, const ParticleKey& key) {
        return t < key.age;
    };
    const auto next = std::upper_bound(keys.begin(), keys.end(), age, before);
    if (next == keys.begin())
        return keys.front().value;
    if (next == keys.end())
        return keys.back().value;
    const auto& previous = *(next - 1);
    const auto t = (age - previous.age) / (next->age - previous.age);
    std::array<double, 3> result{};
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = std::lerp(previous.value[i], next->value[i], t);
    return result;
}

ParticleSystemData::ParticleSystemData(Json definition,
                                       std::string with_editor,
                                       std::string bake_source)
    : definition_(std::move(definition))
    , with_editor_(std::move(with_editor))
    , bake_source_(std::move(bake_source)) {
    for (const auto& row : definition_.at("emitters")) {
        ParticleEmitter emitter{Text(row.at("id")),
                                Text(row.at("space")),
                                row.at("max_particles").get<std::uint32_t>(),
                                {}};
        for (const auto& item : row.at("modules")) {
            ParticleModule module{Text(item.at("op")), item.value("id", ""), item, {}};
            for (const auto& [name, value] : item.items()) {
                if (module.op == "life" && value.is_array())
                    module.curves.push_back(Curve(name, value));
                else if (value.contains("curve"))
                    module.curves.push_back(
                        Curve(name, value.at("curve"), Text(value.at("input")).substr(1)));
            }
            emitter.modules.push_back(std::move(module));
        }
        emitters_.push_back(std::move(emitter));
    }
}

std::string ParticleSystemData::formatted() const {
    const auto& compact = with_editor_.empty() ? bake_source_ : with_editor_;
    const auto& schema = ParticleSystemSchema();
    const auto document = strict_json::ParseStrict(compact, schema.at("x-maxDepth").get<int>());
    if (compact.size() + IndentBytes(document) + 1 > schema.at("x-maxBytes").get<std::size_t>())
        return compact;
    return document.dump(2) + "\n";
}

ParticleResult
Detail::ParticleReader::parse(std::string_view source, ParticleChecksums checksums, bool embedded) {
    const auto& file = file_;
    ParticleResult result;
    const auto& schema = ParticleSystemSchema();
    const auto limit = schema.at("x-maxBytes").get<std::size_t>();
    const auto name = Filesystem::GenericUtf8PathString(file);
    if (source.size() > limit) {
        result.diagnostics.push_back(
            {name, "size", "", "Effect too large", "at most " + std::to_string(limit) + " bytes"});
        return result;
    }
    Json document;
    try {
        if (source.find('\0') != std::string_view::npos)
            strict_json::Refuse("embedded null byte");
        document = strict_json::ParseStrict(source, schema.at("x-maxDepth").get<int>());
    } catch (const Json::exception& exception) {
        result.diagnostics.push_back(
            {name, "json", "", exception.what(), "UTF-8 JSON with finite numbers"});
        return result;
    } catch (const std::invalid_argument& exception) {
        result.diagnostics.push_back({name,
                                      "json",
                                      "",
                                      exception.what(),
                                      "unique keys, depth <= " + schema.at("x-maxDepth").dump()});
        return result;
    }
    NormalizeNumbers(document);
    std::string compact;
    if (embedded) {
        compact = document.dump();
        if (document.contains("editor") || compact != source) {
            result.diagnostics.push_back(
                {name, "bake_tables", "", "Noncanonical source", "compact JSON without editor"});
            return result;
        }
    }
    Validation validation(file, result.diagnostics);
    validation.check(document, *directory_, checksums);
    if (!result.diagnostics.empty())
        return result;
    std::string with_editor;
    if (document.contains("editor")) {
        with_editor = document.dump();
        document.erase("editor");
    }
    if (!embedded)
        compact = document.dump();
    if (with_editor.size() > limit || compact.size() > limit) {
        result.diagnostics.push_back(
            {name, "size", "", "Canonical form too large", std::to_string(limit) + " bytes"});
        return result;
    }
    validation.applyDefaults(document);
    result.system =
        ParticleSystemData(std::move(document), std::move(with_editor), std::move(compact));
    result.system->input_files_ = std::move(directory_->inputs);
    return result;
}

ParticleResult
Detail::ParticleReader::read(ParticleChecksums checksums, bool binary, std::string_view expected) {
    const auto limit =
        binary ? kMaxParticleBakeBytes : ParticleSystemSchema().at("x-maxBytes").get<std::size_t>();
    std::string bytes;
    try {
        bytes = directory_->read(file_.filename(), limit);
    } catch (const std::length_error&) {
        return {std::nullopt,
                {{Filesystem::GenericUtf8PathString(file_),
                  binary ? "bake_bounds" : "size",
                  "",
                  "Input too large",
                  "at most " + std::to_string(limit) + " bytes"}}};
    } catch (const std::exception&) {
        return {std::nullopt,
                {{Filesystem::GenericUtf8PathString(file_),
                  "source_io",
                  "",
                  "Cannot read input",
                  "readable regular file"}}};
    }
    if (binary)
        return load({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}, expected);
    return parse(bytes, checksums);
}

ParticleResult
ParseParticleSystem(std::string_view source, const fs::path& file, ParticleChecksums checksums) {
    return Detail::ParticleReader(file).parse(source, checksums);
}

ParticleResult ReadParticleSystem(const fs::path& file, ParticleChecksums checksums) {
    return Detail::ParticleReader(file).read(checksums, false);
}

} // namespace Luminumbra::Authoring
