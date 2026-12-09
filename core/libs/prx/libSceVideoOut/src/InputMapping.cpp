#include "prx/libScePad/include/InputMapping.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>

#include "SDL_joystick.h"
#include "SDL_keyboard.h"
#include "SDL_filesystem.h"
#include "prx/libc/include/general/LogMacros.hpp"

namespace {
const char* compatEnv(const char* newName, const char* legacyName) {
    if (const char* value = std::getenv(newName)) return value;
    return std::getenv(legacyName);
}
}

namespace {

struct InputAction {
    std::string_view name;
    Pad::InputControl control;
    Pad::PadButton button;
};

constexpr auto actions = std::array{
    InputAction{"Cross", Pad::InputControl::Button, Pad::PadButton::Cross},
    InputAction{"Circle", Pad::InputControl::Button, Pad::PadButton::Circle},
    InputAction{"Triangle", Pad::InputControl::Button, Pad::PadButton::Triangle},
    InputAction{"Square", Pad::InputControl::Button, Pad::PadButton::Square},
    InputAction{"L1", Pad::InputControl::Button, Pad::PadButton::L1},
    InputAction{"R1", Pad::InputControl::Button, Pad::PadButton::R1},
    InputAction{"L2", Pad::InputControl::Button, Pad::PadButton::L2},
    InputAction{"R2", Pad::InputControl::Button, Pad::PadButton::R2},
    InputAction{"L3", Pad::InputControl::Button, Pad::PadButton::L3},
    InputAction{"R3", Pad::InputControl::Button, Pad::PadButton::R3},
    InputAction{"Options", Pad::InputControl::Button, Pad::PadButton::Options},
    InputAction{"Up", Pad::InputControl::Button, Pad::PadButton::Up},
    InputAction{"Right", Pad::InputControl::Button, Pad::PadButton::Right},
    InputAction{"Down", Pad::InputControl::Button, Pad::PadButton::Down},
    InputAction{"Left", Pad::InputControl::Button, Pad::PadButton::Left},
    InputAction{"LeftStickLeft", Pad::InputControl::LeftStickLeft, Pad::PadButton::None},
    InputAction{"LeftStickRight", Pad::InputControl::LeftStickRight, Pad::PadButton::None},
    InputAction{"LeftStickUp", Pad::InputControl::LeftStickUp, Pad::PadButton::None},
    InputAction{"LeftStickDown", Pad::InputControl::LeftStickDown, Pad::PadButton::None},
    InputAction{"RightStickLeft", Pad::InputControl::RightStickLeft, Pad::PadButton::None},
    InputAction{"RightStickRight", Pad::InputControl::RightStickRight, Pad::PadButton::None},
    InputAction{"RightStickUp", Pad::InputControl::RightStickUp, Pad::PadButton::None},
    InputAction{"RightStickDown", Pad::InputControl::RightStickDown, Pad::PadButton::None},
    InputAction{"TouchLeft", Pad::InputControl::TouchLeft, Pad::PadButton::None},
    InputAction{"TouchRight", Pad::InputControl::TouchRight, Pad::PadButton::None},
    InputAction{"ToggleMouse", Pad::InputControl::ToggleMouse, Pad::PadButton::None},
    InputAction{"ToggleFullscreen", Pad::InputControl::ToggleFullscreen, Pad::PadButton::None},
    InputAction{"Steering", Pad::InputControl::Steering, Pad::PadButton::None},
    InputAction{"Throttle", Pad::InputControl::Throttle, Pad::PadButton::None},
    InputAction{"Brake", Pad::InputControl::Brake, Pad::PadButton::None},
    InputAction{"Clutch", Pad::InputControl::Clutch, Pad::PadButton::None},
    // FEAT-RT-057: H-shifter actions for the pad data's gear byte; joystick-only below.
    InputAction{"Gear1", Pad::InputControl::Gear1, Pad::PadButton::None},
    InputAction{"Gear2", Pad::InputControl::Gear2, Pad::PadButton::None},
    InputAction{"Gear3", Pad::InputControl::Gear3, Pad::PadButton::None},
    InputAction{"Gear4", Pad::InputControl::Gear4, Pad::PadButton::None},
    InputAction{"Gear5", Pad::InputControl::Gear5, Pad::PadButton::None},
    InputAction{"Gear6", Pad::InputControl::Gear6, Pad::PadButton::None},
    InputAction{"Gear7", Pad::InputControl::Gear7, Pad::PadButton::None},
    InputAction{"GearR", Pad::InputControl::GearR, Pad::PadButton::None},
    // FEAT-RT-057: the handbrake is a wheel input, not an ordinary pad button.
    InputAction{"Handbrake", Pad::InputControl::Handbrake, Pad::PadButton::None}
};

bool isAnalog(Pad::InputControl control) {
    return control == Pad::InputControl::Steering || control == Pad::InputControl::Throttle || control == Pad::InputControl::Brake ||
        control == Pad::InputControl::Clutch || Pad::isHandbrake(control); // FEAT-RT-057
}

std::string upper(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char character) {
        return static_cast<char>(std::toupper(character));
    });
    return result;
}

std::string_view trim(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())) != 0) value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())) != 0) value.remove_suffix(1);
    return value;
}

const InputAction* findAction(std::string_view name) {
    const auto normalized = upper(name);
    for (const auto& action : actions) {
        if (upper(action.name) == normalized) return &action;
    }
    return nullptr;
}

bool matchesAction(const Pad::InputBinding& binding, const InputAction& action) {
    if (action.control == Pad::InputControl::Button) {
        return binding.control == Pad::InputControl::Button && binding.button == action.button;
    }
    return binding.control == action.control;
}

Pad::MouseButton parseMouseButton(std::string_view name) {
    const auto normalized = upper(name);
    if (normalized == "LEFT") return Pad::MouseButton::Left;
    if (normalized == "MIDDLE") return Pad::MouseButton::Middle;
    if (normalized == "RIGHT") return Pad::MouseButton::Right;
    if (normalized == "X1") return Pad::MouseButton::X1;
    if (normalized == "X2") return Pad::MouseButton::X2;
    throw std::runtime_error("unknown mouse button '" + std::string(name) + "'");
}

int parseIndex(std::string_view value, const char* what) {
    if (value.empty() || value.size() > 3 || !std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
        throw std::runtime_error(std::string(what) + " must be a number");
    }
    return std::stoi(std::string(value));
}

// JOYAXIS:<n>[:INVERT][@device], JOYBUTTON:<n>[@device] or JOYHAT:<UP|DOWN|LEFT|RIGHT>[@device].
Pad::JoystickBinding parseJoystickBinding(const InputAction& action, const std::string& type, std::string_view value) {
    Pad::JoystickBinding binding{action.control, action.button};
    if (const auto at = value.find('@'); at != std::string_view::npos) {
        binding.device = std::string(trim(value.substr(at + 1)));
        if (binding.device.empty()) throw std::runtime_error("device name after '@' is empty");
        value = trim(value.substr(0, at));
    }
    if (type == "JOYAXIS") {
        // FEAT-RT-057: Handbrake joins the analog JOYAXIS actions; directional actions keep theirs.
        if (!isAnalog(action.control) && !Pad::IsDirectional(action.control, action.button)) {
            throw std::runtime_error("JOYAXIS can only map to Steering, Throttle, Brake, Clutch, Handbrake, a dpad direction or a stick direction");
        }
        if (const auto colon = value.find(':'); colon != std::string_view::npos) {
            if (upper(trim(value.substr(colon + 1))) != "INVERT") throw std::runtime_error("axis option must be INVERT");
            binding.invert = true;
            value = trim(value.substr(0, colon));
        }
        binding.axis = parseIndex(value, "joystick axis");
        return binding;
    }
    // FEAT-RT-057: Handbrake can also use JOYBUTTON/JOYHAT as a digital input; other analog
    // actions keep requiring JOYAXIS.
    if (isAnalog(action.control) && !Pad::isHandbrake(action.control)) throw std::runtime_error(std::string(action.name) + " can only use JOYAXIS");
    // FEAT-RT-057: gears are discrete H-shifter inputs, not keyboard or mouse actions.
    if (Pad::isGear(action.control) && type != "JOYBUTTON" && type != "JOYHAT") {
        throw std::runtime_error(std::string(action.name) + " can only use JOYBUTTON or JOYHAT");
    }
    if (action.control == Pad::InputControl::ToggleFullscreen || action.control == Pad::InputControl::ToggleMouse) {
        throw std::runtime_error(std::string(action.name) + " cannot use a joystick");
    }
    if (type == "JOYBUTTON") {
        binding.joystickButton = parseIndex(value, "joystick button");
        return binding;
    }
    const auto direction = upper(value);
    if (direction == "UP") binding.hat = SDL_HAT_UP;
    else if (direction == "DOWN") binding.hat = SDL_HAT_DOWN;
    else if (direction == "LEFT") binding.hat = SDL_HAT_LEFT;
    else if (direction == "RIGHT") binding.hat = SDL_HAT_RIGHT;
    else throw std::runtime_error("joystick hat direction must be UP, DOWN, LEFT or RIGHT");
    return binding;
}

Pad::InputBinding parseBinding(const InputAction& action, std::string_view source) {
    // FEAT-RT-057: Handbrake also accepts KEY/MOUSE/WHEEL as a digital input; other analog actions
    // keep requiring JOYAXIS.
    if (isAnalog(action.control) && !Pad::isHandbrake(action.control)) throw std::runtime_error(std::string(action.name) + " can only use JOYAXIS");
    // FEAT-RT-057: gear actions only exist as joystick (JOYBUTTON/JOYHAT) bindings.
    if (Pad::isGear(action.control)) throw std::runtime_error(std::string(action.name) + " can only use a joystick");
    const auto separator = source.find(':');
    if (separator == std::string_view::npos) throw std::runtime_error("source must use TYPE:VALUE format");
    const auto type = upper(trim(source.substr(0, separator)));
    const auto value = trim(source.substr(separator + 1));
    if (value.empty()) throw std::runtime_error("source value is empty");

    if (type == "KEY") {
        const std::string keyName(value);
        const auto key = SDL_GetScancodeFromName(keyName.c_str());
        if (key == SDL_SCANCODE_UNKNOWN) throw std::runtime_error("unknown SDL key name '" + keyName + "'");
        return {key, Pad::MouseButton::None, action.control, action.button, 0};
    }
    if (type == "MOUSE") {
        if (action.control == Pad::InputControl::ToggleFullscreen) {
            throw std::runtime_error("ToggleFullscreen can only use a keyboard key");
        }
        return {SDL_SCANCODE_UNKNOWN, parseMouseButton(value), action.control, action.button, 0};
    }
    if (type == "WHEEL") {
        // FEAT-RT-057: Handbrake is the one non-button action that treats the wheel as digital.
        if (action.control != Pad::InputControl::Button && !Pad::isHandbrake(action.control)) {
            throw std::runtime_error("mouse wheel can only map to a pad button");
        }
        const auto direction = upper(value);
        if (direction == "UP") return {SDL_SCANCODE_UNKNOWN, Pad::MouseButton::None, action.control, action.button, 1};
        if (direction == "DOWN") return {SDL_SCANCODE_UNKNOWN, Pad::MouseButton::None, action.control, action.button, -1};
        throw std::runtime_error("mouse wheel direction must be UP or DOWN");
    }
    throw std::runtime_error("source type must be KEY, MOUSE, WHEEL, JOYAXIS, JOYBUTTON or JOYHAT");
}

[[noreturn]] void invalidLine(const std::filesystem::path& path, std::size_t line, const std::string& reason) {
    throw std::runtime_error("Pad: invalid input mapping " + path.string() + ":" + std::to_string(line) + ": " + reason);
}

std::filesystem::path defaultConfigPath() {
    std::unique_ptr<char, decltype(&SDL_free)> basePath(SDL_GetBasePath(), SDL_free);
    if (basePath) return std::filesystem::path(basePath.get()) / "ryty-input.ini";
    return "ryty-input.ini";
}

}

std::vector<Pad::InputBinding> Pad::LoadInputMapping() {
    return LoadInputConfig().bindings;
}

Pad::InputConfig Pad::LoadInputConfig() {
    InputConfig config;
    auto& bindings = config.bindings;
    bindings.assign(InputMapping.begin(), InputMapping.end());
    const char* configuredPath = compatEnv("RTY_INPUT_CONFIG", "ANYPS5_INPUT_CONFIG");
    const bool explicitPath = configuredPath != nullptr && configuredPath[0] != '\0';
    const std::filesystem::path path = explicitPath ? configuredPath : defaultConfigPath();
    std::ifstream file(path);
    if (!file) {
        if (explicitPath || std::filesystem::exists(path)) {
            throw std::runtime_error("Pad: cannot read input mapping '" + path.string() + "'");
        }
        return config;
    }

    std::unordered_set<std::string> overriddenActions;
    std::string line;
    std::size_t lineNumber = 0;
    while (std::getline(file, line)) {
        ++lineNumber;
        if (lineNumber == 1 && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
        const auto comment = line.find_first_of("#;");
        const std::string_view content = trim(std::string_view(line).substr(0, comment));
        if (content.empty()) continue;
        const auto separator = content.find('=');
        if (separator == std::string_view::npos) invalidLine(path, lineNumber, "expected Action = TYPE:VALUE");

        const auto actionName = trim(content.substr(0, separator));
        const auto source = trim(content.substr(separator + 1));
        const auto* action = findAction(actionName);
        if (action == nullptr) invalidLine(path, lineNumber, "unknown action '" + std::string(actionName) + "'");
        if (source.empty()) invalidLine(path, lineNumber, "source is empty");

        try {
            const auto sourceType = upper(trim(source.substr(0, source.find(':'))));
            if (sourceType == "JOYAXIS" || sourceType == "JOYBUTTON" || sourceType == "JOYHAT") {
                const auto colon = source.find(':');
                if (colon == std::string_view::npos || trim(source.substr(colon + 1)).empty()) throw std::runtime_error("source value is empty");
                config.joystickBindings.push_back(parseJoystickBinding(*action, sourceType, trim(source.substr(colon + 1))));
                if (action->control == InputControl::Button) config.joystickButtons.push_back(action->button);
                else config.joystickControls.push_back(action->control);
                continue;
            }
            auto binding = parseBinding(*action, source);
            // FEAT-RT-057: these sources are still read, but RyGT does not apply them to the handbrake.
            if (Pad::isHandbrake(action->control) && (sourceType == "KEY" || sourceType == "MOUSE" || sourceType == "WHEEL")) {
                APS5_LOG_ERR("Pad: ignoring %s handbrake binding at %s:%zu; use JOYAXIS, JOYBUTTON or JOYHAT",
                    sourceType.c_str(), path.string().c_str(), lineNumber);
            }
            const auto normalizedAction = upper(action->name);
            if (overriddenActions.insert(normalizedAction).second) {
                std::erase_if(bindings, [action](const InputBinding& existing) { return matchesAction(existing, *action); });
            }
            const bool duplicate = std::any_of(bindings.begin(), bindings.end(), [&binding](const InputBinding& existing) {
                return existing.key == binding.key && existing.mouseButton == binding.mouseButton &&
                    existing.control == binding.control && existing.button == binding.button &&
                    existing.wheelDirection == binding.wheelDirection;
            });
            if (!duplicate) bindings.push_back(binding);
        } catch (const std::runtime_error& error) {
            invalidLine(path, lineNumber, error.what());
        }
    }
    if (file.bad()) throw std::runtime_error("Pad: cannot read input mapping '" + path.string() + "'");

    return config;
}
