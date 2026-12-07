# microReticulum as an ESP-IDF component.
#
# microReticulum is an Arduino library, so this wraps it with the small shim in
# shim/ (see the comment at the top of arduino_shim.h) rather than requiring the
# Arduino framework. It was proven to compile and link against ESP-IDF 5.3.1
# with no Arduino present on the Nano ESP32 port of TinyNode, which is where
# this file comes from; the differences here are noted below.
#
# microReticulum and its Arduino dependencies are vendored under third_party/,
# so this builds from this repository alone:
#
#   TD_RNS_DIR    third_party/microReticulum
#   TD_RNS_DEPS   third_party/arduino, holding ArduinoJson, microStore,
#                 DebugLog, ArxContainer, ArxTypeTraits and Crypto
#
# WHAT IS DIFFERENT FROM THE NANO PORT. That port also compiled microLXMF, the
# LoRa interface and a sensors/relay/Tang layer, because it is a full Reticulum
# node. This one is the minimal node: identity, transport and a UDP interface,
# so that the watch appears on a real Reticulum network over WiFi. LXMF and the
# radio are separate cycles.
#
# There is also no WiFi code here. On the Nano port the UDP interface had to be
# brought up after an explicit esp_wifi_init/connect because that board has no
# other network stack; this port already owns WiFi in ports/esp_idf/app/
# net_esp.c, and microReticulum's UDPInterface compiles to its POSIX socket path
# (lwIP serves it) when ARDUINO is undefined. So this component only needs the
# link to be up, not to create it.

set(TD_TP_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../../third_party")
set(TD_RNS_DIR "${TD_TP_DIR}/microReticulum"
    CACHE PATH "microReticulum checkout")
set(TD_RNS_DEPS "${TD_TP_DIR}/arduino"
    CACHE PATH "microReticulum Arduino dependencies (ArduinoJson, microStore, ...)")

get_filename_component(TD_RNS_DIR "${TD_RNS_DIR}" ABSOLUTE)
get_filename_component(TD_RNS_DEPS "${TD_RNS_DEPS}" ABSOLUTE)

if(NOT EXISTS "${TD_RNS_DIR}/src/microReticulum/Reticulum.h")
    message(FATAL_ERROR
        "microReticulum not found at TD_RNS_DIR='${TD_RNS_DIR}'. "
        "Pass -DTD_RNS_DIR=/path/to/microReticulum.")
endif()
if(NOT EXISTS "${TD_RNS_DEPS}/ArduinoJson/src/ArduinoJson.h")
    message(FATAL_ERROR
        "microReticulum dependencies not found at TD_RNS_DEPS='${TD_RNS_DEPS}'.")
endif()

# NOTE: CONFIGURE_DEPENDS cannot be used here. ESP-IDF evaluates component
# CMakeLists in script mode (-P), and CMake rejects CONFIGURE_DEPENDS there.
# A new .cpp in the vendored tree therefore needs one clean reconfigure; this
# glob does pick it up once that happens.
file(GLOB_RECURSE TD_RNS_SRC "${TD_RNS_DIR}/src/microReticulum/*.cpp")
# ArduinoJson is header-only for the parts microReticulum uses; the Crypto
# library is not -- its .cpp files have to be compiled in.
file(GLOB TD_CRYPTO_SRC "${TD_RNS_DEPS}/Crypto/*.cpp")
# AESEsp32.cpp is Arduino-specific hardware glue; the portable AES is used.
list(FILTER TD_CRYPTO_SRC EXCLUDE REGEX "AESEsp32")
# The UDP interface lives in the microReticulum examples, not src/. Compiled
# here with ARDUINO undefined so it takes its POSIX socket path.
set(TD_UDP_DIR "${TD_RNS_DIR}/examples/common/udp_interface")

idf_component_register(
    SRCS ${TD_RNS_SRC} ${TD_CRYPTO_SRC} "nanosleep.c" "${TD_UDP_DIR}/UDPInterface.cpp"
    INCLUDE_DIRS
        "shim"
        "${TD_UDP_DIR}"
        "${TD_RNS_DIR}/src"
        "${TD_RNS_DIR}/src/microReticulum"
        "${TD_RNS_DEPS}/ArduinoJson/src"
        "${TD_RNS_DEPS}/microStore/include"
        "${TD_RNS_DEPS}/microStore/src"
        "${TD_RNS_DEPS}/DebugLog"
        "${TD_RNS_DEPS}/ArxContainer"
        "${TD_RNS_DEPS}/ArxTypeTraits"
        "${TD_RNS_DEPS}/ArxTypeTraits/ArxTypeTraits"
        "${TD_RNS_DEPS}/Crypto"
        "${TD_RNS_DEPS}/Crypto/utility"
        "${TD_TP_DIR}/MsgPack-vendored"
    REQUIRES esp_hw_support esp_timer esp_rom lwip
)

# third-party code: keep the warnings out of the build log, but keep the
# exception support microReticulum needs. This is the only component in this
# port compiled with -fexceptions.
target_compile_options(${COMPONENT_LIB} PRIVATE -w -std=gnu++17 -fexceptions)

# The shim is C++ (it declares a class), so it is force-included into the C++
# sources only. nanosleep.c is plain C and must not see it.
set(TD_RNS_CPP_SRC ${TD_RNS_SRC} ${TD_CRYPTO_SRC} "${TD_UDP_DIR}/UDPInterface.cpp")
set_source_files_properties(${TD_RNS_CPP_SRC} PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_LIST_DIR}/shim/arduino_shim.h")

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    RNS_LOG_LEVEL=RNS_LOG_LEVEL_WARNING
    # ASK RETICULUM TO ALLOCATE IN PSRAM, NOT INTERNAL RAM.
    #
    # Internal RAM is this board's scarcest pool: the desktop leaves about 32 KB
    # and a full transport plus LXMF took 13.5 KB of it. microReticulum has an
    # allocator seam for exactly this, and the containers it keeps for the path
    # table and destination table are long-lived -- so they belong in the 7.7 MB
    # of PSRAM that is otherwise idle rather than in the kilobytes that matter.
    #
    # RNS_PSRAM_ALLOCATOR is 2. BOARD_HAS_PSRAM is required by Memory.h or the
    # build stops with an #error. PUBLIC, because the lxm component and main
    # instantiate templates against the same allocator and must agree.
    #
    # The allocator falls back to internal malloc when ps_malloc fails, so a
    # PSRAM exhaustion degrades rather than faults.
    BOARD_HAS_PSRAM=1
    RNS_DEFAULT_ALLOCATOR=2
    RNS_CONTAINER_ALLOCATOR=2
)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    MSGPACK_USE_BOOST=OFF
    RNS_USE_FS
    USTORE_USE_POSIXFS
    USTORE_USE_STDIOFS
    # The file-backed known-destination store does not retain on this stack:
    # announces validate and enter the path table, but Identity::recall() never
    # returns the key again, so every reply fails with "identity not known".
    # With this at 0 the library picks its BasicHeapStore instead and recall
    # works. Measured on the Nano ESP32 port before this file was copied.
    RNS_PERSIST_KNOWN_DESTINATIONS=0
)

# microReticulum includes MsgPack.h and reaches for its own dependencies by
# bare name, so the include paths above have to be transitive for anything that
# includes Reticulum.h from outside this component.
target_include_directories(${COMPONENT_LIB} PUBLIC
    "${CMAKE_CURRENT_LIST_DIR}/shim"
    "${TD_RNS_DIR}/src"
    "${TD_RNS_DIR}/src/microReticulum"
)
