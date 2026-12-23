#ifndef _LED_H_
#define _LED_H_

class Led {
public:
    virtual ~Led() = default;
    // Set the led state based on the device state
    virtual void OnStateChanged() = 0;
    // Something the user asked for could not be done
    virtual void BlinkError() {}
    // The wake word or the key has been heard: Nexus listens from now
    virtual void OnActivated() {}
    // The two colours of the character, 0xRRGGBB: while it listens or thinks, and while it speaks
    virtual void SetColors(int color, int speak_color) {}
};


class NoLed : public Led {
public:
    virtual void OnStateChanged() override {}
};

#endif // _LED_H_
