#pragma once

#include <string>
#include <vector>
#include <stdint.h>

// Fullscreen MyGUI + GDI+ visual overlay for LastStand.
// Must only create/update MyGUI widgets on the main/render thread.
class LastStandOverlay
{
public:
    LastStandOverlay();
    ~LastStandOverlay();

    // Loads laststand1.png, laststand2.png, laststand3.png via GDI+.
    bool Init(const std::string& assetsDir);
    void Shutdown();

    // Starts (or restarts) the blackout + 8 FPS RGB-jittered image cycle.
    // Must be called on the main/render thread.
    void Start();

    // Advances the visual state using wall-clock elapsed seconds since trigger.
    // Returns true while the overlay remains visible; false once fadeout finishes (>= 10.7s).
    bool Update(float elapsedSec);

    // Immediately hides the overlay (e.g. on game reset).
    void Stop();

private:
    struct Impl;
    Impl* m_impl;

    LastStandOverlay(const LastStandOverlay&);
    LastStandOverlay& operator=(const LastStandOverlay&);
};
