#include "wireless_type.h"

const char* const wireless_type_names[WirelessTypeCount] = {
    [WirelessTypeWifi] = "WiFi (dev board)",
    [WirelessTypeBluetooth] = "Bluetooth",
    [WirelessTypeSubGhz] = "Sub-GHz",
    [WirelessTypeInfrared] = "Infrared",
    [WirelessTypeRfid] = "RFID (125 kHz)",
    [WirelessTypeNfc] = "NFC",
    [WirelessTypeCableFinder] = "Cable Finder",
};

const char* const wireless_type_names_short[WirelessTypeCount] = {
    [WirelessTypeWifi] = "WiFi",
    [WirelessTypeBluetooth] = "BT",
    [WirelessTypeSubGhz] = "SubGHz",
    [WirelessTypeInfrared] = "IR",
    [WirelessTypeRfid] = "RFID",
    [WirelessTypeNfc] = "NFC",
    [WirelessTypeCableFinder] = "Cable",
};
