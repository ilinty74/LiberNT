#
# PROJECT:     LiberNT Atheros AR5212/AR5424 Native 802.11 Miniport
# LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
# PURPOSE:     Build rules; hal/ is the FreeBSD Atheros HAL (ISC licence)
#

add_definitions(
    -DNDIS620_MINIPORT
    -DNDIS_MINIPORT_DRIVER
    -DNDIS_LEGACY_DRIVER=1)

list(APPEND HAL_SOURCE
    hal/ah.c
    hal/ah_eeprom_v3.c
    hal/ah_regdomain.c
    hal/ar5212/ar2413.c
    hal/ar5212/ar2425.c
    hal/ar5212/ar5111.c
    hal/ar5212/ar5112.c
    hal/ar5212/ar5212_ani.c
    hal/ar5212/ar5212_attach.c
    hal/ar5212/ar5212_beacon.c
    hal/ar5212/ar5212_eeprom.c
    hal/ar5212/ar5212_gpio.c
    hal/ar5212/ar5212_interrupts.c
    hal/ar5212/ar5212_keycache.c
    hal/ar5212/ar5212_misc.c
    hal/ar5212/ar5212_phy.c
    hal/ar5212/ar5212_power.c
    hal/ar5212/ar5212_recv.c
    hal/ar5212/ar5212_reset.c
    hal/ar5212/ar5212_rfgain.c
    hal/ar5212/ar5212_xmit.c
    hal/ar5212/ar5413.c
    athhal.c)

# The HAL builds against its own small OS layer, never the NT headers.
add_library(ar5212hal STATIC ${HAL_SOURCE})
target_include_directories(ar5212hal BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/compat
    ${CMAKE_CURRENT_SOURCE_DIR}/hal)
target_compile_options(ar5212hal PRIVATE -w -ffreestanding)
add_dependencies(ar5212hal psdk)

list(APPEND SOURCE
    ar5212.c
    athhw.c
    athos.c
    mlme.c
    oid.c
    ar5212.h)

include_directories(${REACTOS_SOURCE_DIR}/sdk/lib/drivers/rsna_supplicant)

add_library(ar5212 MODULE ${SOURCE} ar5212.rc)
set_module_type(ar5212 kernelmodedriver)
target_link_libraries(ar5212 ar5212hal rsna_supplicant)
add_importlibs(ar5212 ndis ntoskrnl hal)
add_cd_file(TARGET ar5212 DESTINATION reactos/system32/drivers NO_CAB FOR all)
add_driver_inf(ar5212 netar5212.inf)

# Optimised even in debug builds: the network path is CPU-bound at -O0.
target_compile_options(ar5212 PRIVATE -O2)

# Optimised even in debug builds: the network path is CPU-bound at -O0.
target_compile_options(ar5212hal PRIVATE -O2)
