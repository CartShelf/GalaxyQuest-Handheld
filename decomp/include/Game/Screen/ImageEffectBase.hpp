#pragma once

#include "Game/NameObj/NameObj.hpp"

class ImageEffectBase : public NameObj {
public:
    /// @brief Creates a new `ImageEffectBase`.
    /// @param pName A pointer to the null-terminated name of the object.
    ImageEffectBase(const char* pName);

    virtual void calcAnim();

    virtual void calcAnimSub() {
    }

    virtual void notifyTurnOn() {
    }

    virtual void notifyTurnOff() {
    }

    virtual void notifyForceOn() {
    }

    virtual void notifyForceOff() {
    }

    bool isSomething() const {
#ifdef TARGET_PC
        // GALAXY_NOFX=1 (test): bloom, depth of field and screen blur are
        // not drawn (their full-screen passes cost the SP's GPU most).
        if (port_image_effects_off()) {
            return false;
        }
#endif
        return _C || _D;
    }

    f32 get_10() const {
        return _10;
    }

    /* 0x0C */ bool _C;
    /* 0x0D */ bool _D;
    /* 0x10 */ f32 _10;
};
