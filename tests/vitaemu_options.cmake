# Runs the built vitaemu with options it must refuse before it opens anything: exit
# status 2, and a message that names the option. No firmware, keys or console needed.
#   cmake -DVITAEMU=<path> -DTWO_THREADS=<whether the build can do that> -P vitaemu_options.cmake
set(second 5)
if(TWO_THREADS)
    set(second 1000001)  # further than it goes
endif()
foreach(case
        "--arm-frseh"
        "--retail-handheld;--kit-port;1234"
        "--retail-handheld;--hdmi"
        "--retail-handheld;--cp-time;1"
        "--retail-handheld;--retail-memory"
        "--untill;0x83"
        "--max-instructions;-1"
        "--max-instructions;12x"
        "--until;0x1ff"
        "--arm-slice;0"
        "--arm-slice"
        "--arm-waits"
        "--two-threads;soon"
        "--two-threads;key"
        "--two-threads;20;--arm-caches"
        "--two-threads;20;--arm-watch"
        "--two-threads;20;--arm-fresh"
        "--syscon;yes"
        "--scene;garden"
        "--trace;mmio,keys"
        "--memory-stick;stick.img;--syscon;model"
        "--sd-card;card.img;--syscon;model"
        "--sd-card;card.img;--memory-stick;stick.img"
        "--sd-adapter;card.img;--syscon;model"
        "--sd-adapter;card.img;--sd-card;card.img"
        "--sd-wiring;CMD=DATA1"
        "--sd-driver"
        "--wifi;--syscon;model"
        "--wifi-rom;rom.bin;--syscon;firmware"
        "--wifi-rom;rom.bin;--wifi;--syscon;firmware;--network;test;--wifi-password;notasecret"
        "--wifi-rom;rom.bin;--wifi;--syscon;firmware;--bluetooth-keyboard"
        "--resume;sleeps;--syscon;model"
        "--resume;sleeps;--syscon;firmware"
        "--sd-driver;--sd-card;card.img"
        "--sd-wiring;CMD=CLK;--sd-adapter;card.img"
        "--usb;usbip:0"
        "--usb-device;1-4"
        "--usb-device;0:1-4;--syscon;model"
        "--usb-device;3:1-4"
        "--usb-device;0:"
        "--usb-device;0:1-4@0"
        "--usb-device;0:controller"
        "--usb-device;2:controller;--retail-tv"
        "--usb-device;0:controller,0:controller;--retail-tv"
        "--usb-device;0:1-1,0:1-2,0:1-3,0:1-4,0:1-5"
        "--usb-device;2:1-4;--network;test"
        "--usb;usbip:65536"
        "--usb;usbip-1"
        "--usb-hub;--network;test;--network-adapter;realtek"
        "--two-threads;5;--accurate"
        "--two-threads;key"
        "--two-threads;${second}"
        "--arm-script")
    list(GET case 0 option)
    execute_process(COMMAND "${VITAEMU}" run --console no-such-console ${case}
                    RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
    if(NOT status STREQUAL "2")
        message(SEND_ERROR "vitaemu run ${case}: exit status ${status}, not 2: ${err}")
    endif()
    string(FIND "${err}" "${option}" at)
    if(at EQUAL -1)
        message(SEND_ERROR "vitaemu run ${case}: the message does not name ${option}: ${err}")
    endif()
endforeach()
# One that it knows, without a value, is not taken for a mistake: the console is.
execute_process(COMMAND "${VITAEMU}" run --console no-such-console --arm-fresh --until 0x83
                RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 20)
if(NOT status STREQUAL "1")
    message(SEND_ERROR "vitaemu run --arm-fresh: exit status ${status}, not 1: ${err}")
endif()
