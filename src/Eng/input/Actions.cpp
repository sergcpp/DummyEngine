#include "Actions.h"

#include <algorithm>

namespace {
constexpr uint32_t ACTION_COUNT = uint32_t(Eng::eActionId::_Count);
} // namespace

void Eng::ActionMap::BindKey(eActionId action, uint32_t keycode) {
    AddBinding(action, keycode, eSource::Key, 0.0f);
}

void Eng::ActionMap::BindMouseButton(eActionId action, uint32_t button) {
    AddBinding(action, button, eSource::MouseButton, 0.0f);
}

void Eng::ActionMap::BindGamepadButton(eActionId action, uint32_t code) {
    AddBinding(action, code, eSource::GamepadButton, 0.0f);
}

void Eng::ActionMap::BindGamepadAxis(eActionId action, uint32_t axis, float scale) {
    AddBinding(action, axis, eSource::GamepadAxis, scale);
}

void Eng::ActionMap::AddBinding(eActionId action, uint32_t code, eSource source, float scale) {
    if (action < eActionId::MoveForward || action >= eActionId::_Count) {
        return;
    }
    bindings_.push_back({action, code, source, scale});
    live_.emplace_back();
}

void Eng::ActionMap::OnEvent(const input_event_t &evt) {
    for (size_t i = 0; i < bindings_.size(); ++i) {
        const Binding &b = bindings_[i];
        Live &l = live_[i];

        switch (evt.type) {
        case eInputEvent::KeyDown:
        case eInputEvent::KeyUp: {
            if (b.source == eSource::Key && b.code == evt.code) {
                l.down = evt.type == eInputEvent::KeyDown;
            }
        } break;
        case eInputEvent::MouseButtonDown:
        case eInputEvent::MouseButtonUp: {
            if (b.source == eSource::MouseButton && b.code == evt.code) {
                l.down = evt.type == eInputEvent::MouseButtonDown;
            }
        } break;
        case eInputEvent::GamepadButtonDown:
        case eInputEvent::GamepadButtonUp: {
            if (b.source == eSource::GamepadButton && b.code + GAMEPAD_CODE_OFFSET == evt.code) {
                l.down = evt.type == eInputEvent::GamepadButtonDown;
            }
        } break;
        case eInputEvent::GamepadAxis: {
            if (b.source == eSource::GamepadAxis && b.code == evt.code) {
                l.value = evt.move[0] * b.scale;
            }
        } break;
        default:
            break;
        }
    }
}

void Eng::ActionMap::Update() {
    if (states_.size() != ACTION_COUNT) {
        states_.resize(ACTION_COUNT);
    }

    float digital[ACTION_COUNT] = {};
    float axis[ACTION_COUNT] = {};

    for (size_t i = 0; i < bindings_.size(); ++i) {
        const Binding &b = bindings_[i];
        if (b.source == eSource::GamepadAxis) {
            axis[uint32_t(b.action)] += live_[i].value;
        } else if (live_[i].down) {
            digital[uint32_t(b.action)] = 1.0f;
        }
    }

    for (uint32_t a = 0; a < ACTION_COUNT; ++a) {
        ActionState &s = states_[a];
        axis[a] = std::clamp(axis[a], -1.0f, 1.0f);
        s.just_pressed = digital[a] > 0 && !s.down;
        s.just_released = digital[a] == 0 && s.down;
        s.down = digital[a] > 0;
        s.axis = axis[a];
        s.value = std::clamp(digital[a] + axis[a], -1.0f, 1.0f);
    }
}

void Eng::ActionMap::EndFrame() {
    for (ActionState &s : states_) {
        s.just_pressed = false;
        s.just_released = false;
    }
}

bool Eng::ActionMap::IsDown(eActionId action) const {
    return states_.size() == ACTION_COUNT && action >= eActionId::MoveForward && action < eActionId::_Count &&
           states_[uint32_t(action)].down;
}

bool Eng::ActionMap::JustPressed(eActionId action) const {
    return states_.size() == ACTION_COUNT && action >= eActionId::MoveForward && action < eActionId::_Count &&
           states_[uint32_t(action)].just_pressed;
}

bool Eng::ActionMap::JustReleased(eActionId action) const {
    return states_.size() == ACTION_COUNT && action >= eActionId::MoveForward && action < eActionId::_Count &&
           states_[uint32_t(action)].just_released;
}

float Eng::ActionMap::Value(eActionId action) const {
    return states_.size() == ACTION_COUNT && action >= eActionId::MoveForward && action < eActionId::_Count
               ? states_[uint32_t(action)].value
               : 0.0f;
}

float Eng::ActionMap::AxisValue(eActionId action) const {
    return states_.size() == ACTION_COUNT && action >= eActionId::MoveForward && action < eActionId::_Count
               ? states_[uint32_t(action)].axis
               : 0.0f;
}
