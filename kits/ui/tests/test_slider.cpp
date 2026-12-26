// The video Quick Look timeline is a Slider. Keep its keyboard contract covered
// independently of a running compositor so seeking remains usable without a mouse.
#include "../ui.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace aurora::ui;

static int checks = 0;
static int failures = 0;

static void check(bool ok, const char* message) {
    ++checks;
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

static bool near(float a, float b) { return std::fabs(a - b) < 1e-5f; }

static bool press(Node* node, uint32_t raw_char) {
    au_key key{};
    key.pressed = 1;
    key.raw_char = raw_char;
    return node->OnKey(key);
}

int main() {
    State<float> position(0.5f);
    int changes = 0;
    float last = -1;
    Desc slider = Slider(position, 0.0f, 1.0f, [&](float value) {
        ++changes;
        last = value;
    });

    check(std::string(slider->Role()) == "slider", "the control exposes the slider role");
    check(slider->CanFocus(), "the timeline can receive keyboard focus");

    check(press(slider.get(), 0x1d), "Right moves the selected time forward");
    check(near(position.get(), 0.55f), "Right advances by one twentieth of the range");
    check(changes == 1 && near(last, position.get()), "a keyboard seek publishes one change");

    check(press(slider.get(), 0x0b), "PageUp is handled");
    check(near(position.get(), 0.75f), "PageUp advances by one fifth of the range");
    check(press(slider.get(), 0x0c), "PageDown is handled");
    check(near(position.get(), 0.55f), "PageDown moves backward by one fifth");

    check(press(slider.get(), 0x01), "Home is handled");
    check(near(position.get(), 0.0f), "Home selects the start of the clip");
    const int lower_bound_changes = changes;
    check(press(slider.get(), 0x1c), "Left at the lower bound stays with the slider");
    check(near(position.get(), 0.0f) && changes == lower_bound_changes,
          "the lower bound remains clamped without publishing a change");

    check(press(slider.get(), 0x04), "End is handled");
    check(near(position.get(), 1.0f), "End selects the clip endpoint");
    const int upper_bound_changes = changes;
    check(press(slider.get(), 0x1d), "Right at the upper bound stays with the slider");
    check(near(position.get(), 1.0f) && changes == upper_bound_changes,
          "the upper bound remains clamped without publishing a change");

    au_key release{};
    release.pressed = 0;
    release.raw_char = 0x1c;
    check(!slider->OnKey(release), "key release does not seek twice");

    State<float> precise(0.5f);
    Desc video_slider = Slider(precise, 0.0f, 1.0f, {}, 0.001f);
    check(press(video_slider.get(), 0x1d), "a precision slider accepts arrow seeking");
    check(near(precise.get(), 0.501f),
          "a caller can use 0.1% keyboard steps for accurate frame seeking");

    std::printf("%d slider checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
