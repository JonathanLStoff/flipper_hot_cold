#include "hot_cold_i.h"
#include <stdlib.h>
#include <string.h>

static bool hot_cold_custom_event_callback(void* context, uint32_t event) {
    HotColdApp* app = context;
    return scene_manager_handle_custom_event(app->scene_manager, event);
}

static bool hot_cold_navigation_event_callback(void* context) {
    HotColdApp* app = context;
    return scene_manager_handle_back_event(app->scene_manager);
}

static HotColdApp* hot_cold_app_alloc(void) {
    HotColdApp* app = malloc(sizeof(HotColdApp));
    memset(app, 0, sizeof(HotColdApp));

    app->gui = furi_record_open(RECORD_GUI);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    app->storage = furi_record_open(RECORD_STORAGE);

    applog_init(app->storage);
    applog("app starting");

    app->scene_manager = scene_manager_alloc(&hot_cold_scene_handlers, app);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, hot_cold_custom_event_callback);
    view_dispatcher_set_navigation_event_callback(
        app->view_dispatcher, hot_cold_navigation_event_callback);

    app->submenu = submenu_alloc();
    view_dispatcher_add_view(
        app->view_dispatcher, HotColdViewSubmenu, submenu_get_view(app->submenu));

    app->variable_item_list = variable_item_list_alloc();
    view_dispatcher_add_view(
        app->view_dispatcher,
        HotColdViewVariableItemList,
        variable_item_list_get_view(app->variable_item_list));

    app->go_view = go_view_alloc();
    view_dispatcher_add_view(app->view_dispatcher, HotColdViewGo, go_view_get_view(app->go_view));

    app->cable_details_box = text_box_alloc();
    text_box_set_font(app->cable_details_box, TextBoxFontText);
    view_dispatcher_add_view(
        app->view_dispatcher,
        HotColdViewCableDetails,
        text_box_get_view(app->cable_details_box));

    app->esp32 = esp32_uart_alloc();
    app->signal_source = signal_source_alloc(app->esp32);
    app->mac_vendor_db = mac_vendor_db_alloc(app->storage);

    app->wireless_type = WirelessTypeWifi;
    app->ir_mode = IrModeAll;
    app->nfc_mode = NfcScanModeCard;
    app->min_signal_index = 0;
    app->sound_enabled = true;

    return app;
}

static void hot_cold_app_free(HotColdApp* app) {
    view_dispatcher_remove_view(app->view_dispatcher, HotColdViewCableDetails);
    text_box_free(app->cable_details_box);

    view_dispatcher_remove_view(app->view_dispatcher, HotColdViewGo);
    go_view_free(app->go_view);

    view_dispatcher_remove_view(app->view_dispatcher, HotColdViewVariableItemList);
    variable_item_list_free(app->variable_item_list);

    view_dispatcher_remove_view(app->view_dispatcher, HotColdViewSubmenu);
    submenu_free(app->submenu);

    view_dispatcher_free(app->view_dispatcher);
    scene_manager_free(app->scene_manager);

    mac_vendor_db_free(app->mac_vendor_db);
    signal_source_free(app->signal_source);
    esp32_uart_free(app->esp32);

    applog("app exiting");
    applog_free();

    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_GUI);

    free(app);
}

int32_t hot_cold_app(void* p) {
    UNUSED(p);
    HotColdApp* app = hot_cold_app_alloc();

    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    scene_manager_next_scene(app->scene_manager, HotColdSceneTypeSelect);

    view_dispatcher_run(app->view_dispatcher);

    hot_cold_app_free(app);
    return 0;
}
