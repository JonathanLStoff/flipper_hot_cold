#include "../hot_cold_i.h"

static void hot_cold_scene_type_select_callback(void* context, uint32_t index) {
    HotColdApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, index);
}

void hot_cold_scene_type_select_on_enter(void* context) {
    HotColdApp* app = context;
    Submenu* submenu = app->submenu;

    submenu_reset(submenu);
    submenu_set_header(submenu, "Track what?");
    for(size_t i = 0; i < WirelessTypeCount; i++) {
        submenu_add_item(
            submenu, wireless_type_names[i], i, hot_cold_scene_type_select_callback, app);
    }

    submenu_set_selected_item(submenu, app->wireless_type);
    view_dispatcher_switch_to_view(app->view_dispatcher, HotColdViewSubmenu);
}

bool hot_cold_scene_type_select_on_event(void* context, SceneManagerEvent event) {
    HotColdApp* app = context;
    if(event.type != SceneManagerEventTypeCustom) return false;

    WirelessType selected = (WirelessType)event.event;
    if(selected != app->wireless_type) {
        // Switching type invalidates whatever device/channel/frequency was
        // picked for the previous type.
        app->target_selector[0] = '\0';
        app->target_mac[0] = '\0';
        app->target_name[0] = '\0';
        app->target_selected = false;
        app->target_is_client = false;
        app->target_channel = 0;
        app->channel = 0;
        app->frequency = 0;
        app->ir_mode = IrModeAll;
        app->min_signal_index = 0;
        app->device_count = 0;
    }
    app->wireless_type = selected;

    scene_manager_next_scene(app->scene_manager, HotColdSceneConfigure);
    return true;
}

void hot_cold_scene_type_select_on_exit(void* context) {
    HotColdApp* app = context;
    submenu_reset(app->submenu);
}
