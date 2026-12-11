        bool stalled = seenAny && dPresents == 0;

        // SESSION 2026-12-11: "no VR and no F10 menu" is almost always THIS, and
        // the log used to say nothing about it - three runs were spent hunting a
        // mod bug that was the game skipping Present.
        //
        // BioShock stops calling Present entirely while its window is OCCLUDED or
        // minimized: DXGI reports the surface occluded and the engine parks in a
        // spin loop, which the [b1r] camera lines show as hundreds of CalcView
        // calls a second against zero presents. Everything VR lives on that one
        // call - the F10 overlay, xrPollEvent (so IDLE can never reach READY),
        // the paced frame loop, and therefore the delayed-VR-start gate, whose
        // clock only advances when it is polled. From the headset or the desktop
        // it looks identical to a mod that failed to load.
        //
        // One line per episode, from the trace thread because the present thread
        // is exactly what is not running. BVR_LOG takes a process-global mutex,
        // which this file otherwise avoids on the tracer's path - accepted here
        // and only here: it is one call per episode, and the alternative is that
        // the single most common "VR never starts" report stays unexplained.
        {
            constexpr int kPresentStallTicks = 3;
            static int zeroTicks = 0;
            static bool saidIt = false;
            if (dPresents == 0 && seenAny) {
                if (++zeroTicks == kPresentStallTicks && !saidIt) {
                    saidIt = true;
                    BVR_LOG("xr: the game has stopped PRESENTing for %d s (%u presents seen "
                            "total, engine still rendering). BioShock skips Present while "
                            "its window is OCCLUDED or minimized, and everything VR hangs "
                            "off that call - F10, xrPollEvent, the paced loop and the "
                            "start gate included. Bring the game window to the front "
                            "(uncover it, do not leave it behind another window); this "
                            "module can do nothing until the game presents again.",
                            zeroTicks, presents);
                }
            } else if (dPresents > 0 && saidIt) {
                BVR_LOG("xr: presenting again (%u/s) - the VR half of the Present path "
                        "can move now", dPresents);
                zeroTicks = 0;
                saidIt = false;
            }
        }
