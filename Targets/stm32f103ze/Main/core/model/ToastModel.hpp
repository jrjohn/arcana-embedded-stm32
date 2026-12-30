#pragma once

#include "Observable.hpp"
#include "F103Models.hpp"
#include <cstring>

namespace arcana {

enum class ToastKind : uint8_t { Working, Progress, Done, Failed };

/** Short message a service wants on the screen. The view model turns it into an LcdEffect. */
class ToastModel : public Model {
public:
    static const uint32_t UNTIL_NEXT = 0x7FFFFFFF;  // no end of its own

    char text[24];        // cut to 23 characters
    uint32_t durationMs;  // 0 = close the toast that is shown
    ToastKind kind;

    ToastModel(ToastKind toastKind, const char* message, uint32_t ms)
        : Model(static_cast<uint8_t>(F103ModelType::Toast))
        , text{}
        , durationMs(ms)
        , kind(toastKind) {
        strncpy(text, message, sizeof(text) - 1);
    }
};

/** From any task, not from an ISR. notify(), not publish(): the model lives on the caller's stack. */
inline void showToast(Observable<ToastModel>* toasts, ToastKind kind, const char* message, uint32_t ms) {
    if (!toasts) return;
    ToastModel model(kind, message, ms);
    toasts->notify(&model);
}

inline void closeToast(Observable<ToastModel>* toasts) {
    showToast(toasts, ToastKind::Done, "", 0);
}

} // namespace arcana
