// shadPS4's emulator settings as the video core uses them: fixed for Dragon's Crown Pro. Only developer
// diagnostics that do not change the rendering are read from the environment (docs/GRAPHICS.md).
#pragma once
#include <cstdlib>
#include <string>
#include "common/types.h"

enum GpuReadbacksMode : int { Disabled, Relaxed, Precise };

/// The vblank rate: 120 Hz with the 120 FPS frame rate cap, else 60 Hz (dcp_settings.cpp). Live.
unsigned DcpVblankFrequency();
/// Blocks the vblank wait cleanly while the Android native drawer has paused the game.
void DcpWaitWhilePaused();

class EmulatorSettingsImpl {
public:
    static EmulatorSettingsImpl* GetInstance() { static EmulatorSettingsImpl s; return &s; }
    static bool Flag(const char* name) {
        const char* v = std::getenv(name);
        return v && v[0] == '1';
    }
    s32 GetGpuId() { return -1; }
    u32 GetInternalScreenWidth() { return 1920; }
    u32 GetInternalScreenHeight() { return 1080; }
    // Precise buffer readbacks are required for Dark Souls II's FaceGen middleware (face/hair
    // meshes and textures written by GPU compute and read back on CPU; Relaxed leaves face black,
    // hair/Character Creator missing, and causes vertex explosions).
    u32 GetReadbacksMode() {
        static const u32 value =
            Flag("DCP_READBACKS_RELAXED") ? GpuReadbacksMode::Relaxed : GpuReadbacksMode::Precise;
        return value;
    }
    u32 GetVblankFrequency() { return DcpVblankFrequency(); }
    u32 GetFrameLimit() { return 0; }
    bool IsCopyGpuBuffers() { return false; }
    bool IsDirectMemoryAccessEnabled() { return false; }
    bool IsDumpShaders() { static const bool value = Flag("DCP_DUMP_SHADERS"); return value; }
    bool IsHdrAllowed() { return false; }
    bool IsNullGPU() { return false; }
    bool IsPatchShaders() { return false; }
    bool IsPipelineCacheArchived() { return false; }
    bool IsPipelineCacheEnabled() { return true; }
    // Linear images the GPU wrote are copied back for the CPU: without it some surfaces stay black.
    bool IsReadbackLinearImagesEnabled() { return true; }
    bool IsRenderdocEnabled() { return false; }
    bool IsShaderCollect() { return false; }
    bool IsUserfaultfdTracking() { return false; }
    bool IsVkCrashDiagnosticEnabled() { return false; }
    bool IsVkGuestMarkersEnabled() { static const bool value = Flag("DCP_VK_MARKERS"); return value; }
    bool IsVkHostMarkersEnabled() { static const bool value = Flag("DCP_VK_MARKERS"); return value; }
    bool IsVkValidationCoreEnabled() { return true; }
    bool IsVkValidationEnabled() { static const bool value = Flag("DCP_VK_VALIDATION"); return value; }
    bool IsVkValidationGpuEnabled() { return false; }
    bool IsVkValidationSyncEnabled() { static const bool value = Flag("DCP_VK_VALIDATION_SYNC"); return value; }
};
#define EmulatorSettings (*EmulatorSettingsImpl::GetInstance())
