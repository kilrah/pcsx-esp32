# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

# USB gamepads and USB Bluetooth adapters on the P4C5 USB-A port.
set(usb_pad_srcs)
set(usb_pad_requires)
if("$ENV{PCSX_BOARD}" STREQUAL "osptek_p4c5")
    if("$ENV{IDF_COMPONENT_MANAGER}" STREQUAL "0")
        set(usb_pad_usb espressif__usb)
    else()
        set(usb_pad_usb usb)
    endif()
    set(usb_pad_requires ${usb_pad_usb} bt esp_partition nvs_flash esp_timer heap log pcsx)
    if(CONFIG_PCSX_P4_USB_PAD)
        list(APPEND usb_pad_srcs "p4_usb_pad.c")
    endif()
    if(CONFIG_PCSX_P4_USB_BT)
        list(APPEND usb_pad_srcs "p4_playstation_pad.c" "p4_bt_pad.c" "p4_usb_bt.c"
            "p4_usb_bt_packet.c" "p4_hid_gamepad.cc"
            "third_party/hid_report_parser/hid_report_parser.cpp")
    elseif(CONFIG_PCSX_P4_USB_PAD)
        list(APPEND usb_pad_srcs "p4_playstation_pad.c")
    endif()
    if(CONFIG_PCSX_P4_USB_PAD_DIAGNOSTICS)
        list(APPEND usb_pad_srcs "p4_usb_trace.c")
    endif()
endif()

idf_component_register(
    SRCS ${usb_pad_srcs}
    INCLUDE_DIRS "include"
    REQUIRED_IDF_TARGETS esp32p4
    REQUIRES esp_common
    PRIV_REQUIRES ${usb_pad_requires}
    LDFRAGMENTS "p4_usb_pad.lf"
)

if(CONFIG_PCSX_P4_USB_BT)
    # Unmodified upstream parser: keep its warnings out of the build.
    target_include_directories(${COMPONENT_LIB} SYSTEM PRIVATE "third_party/hid_report_parser")
    set_source_files_properties("third_party/hid_report_parser/hid_report_parser.cpp"
        PROPERTIES COMPILE_OPTIONS "-w")
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=esp_flash_write_encrypted"
        "-Wl,--undefined=__wrap_esp_flash_write_encrypted")
endif()
if(CONFIG_PCSX_P4_USB_PAD_DIAGNOSTICS)
    # Trace root-port events without changing the USB driver.
    idf_component_get_property(usb_pad_usb_dir ${usb_pad_usb} COMPONENT_DIR)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${usb_pad_usb_dir}/private_include")
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=hcd_port_handle_event"
        "-Wl,--undefined=__wrap_hcd_port_handle_event")
endif()
