#pragma once

#include <gui/scene_manager.h>

#define ADD_SCENE(prefix, name, id) HotColdScene##id,
typedef enum {
#include "hot_cold_scene_config.h"
    HotColdSceneNum,
} HotColdScene;
#undef ADD_SCENE

extern const SceneManagerHandlers hot_cold_scene_handlers;

#define ADD_SCENE(prefix, name, id)                                      \
    void prefix##_scene_##name##_on_enter(void* context);                \
    bool prefix##_scene_##name##_on_event(void* context, SceneManagerEvent event); \
    void prefix##_scene_##name##_on_exit(void* context);
#include "hot_cold_scene_config.h"
#undef ADD_SCENE

// Custom (application-defined) scene manager events, in addition to the
// built-in menu-index events VariableItemList/Submenu already send.
typedef enum {
    HotColdCustomEventDeviceSelected,
    HotColdCustomEventDeviceListUpdated,
    HotColdCustomEventGoRequested,
    HotColdCustomEventGoStopped,
    HotColdCustomEventGoTick,
} HotColdCustomEvent;
