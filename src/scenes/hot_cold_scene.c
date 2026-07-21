#include "hot_cold_scene.h"

#define ADD_SCENE(prefix, name, id) prefix##_scene_##name##_on_enter,
void (*const hot_cold_scene_on_enter_handlers[])(void*) = {
#include "hot_cold_scene_config.h"
};
#undef ADD_SCENE

#define ADD_SCENE(prefix, name, id) prefix##_scene_##name##_on_event,
bool (*const hot_cold_scene_on_event_handlers[])(void* context, SceneManagerEvent event) = {
#include "hot_cold_scene_config.h"
};
#undef ADD_SCENE

#define ADD_SCENE(prefix, name, id) prefix##_scene_##name##_on_exit,
void (*const hot_cold_scene_on_exit_handlers[])(void* context) = {
#include "hot_cold_scene_config.h"
};
#undef ADD_SCENE

const SceneManagerHandlers hot_cold_scene_handlers = {
    .on_enter_handlers = hot_cold_scene_on_enter_handlers,
    .on_event_handlers = hot_cold_scene_on_event_handlers,
    .on_exit_handlers = hot_cold_scene_on_exit_handlers,
    .scene_num = HotColdSceneNum,
};
