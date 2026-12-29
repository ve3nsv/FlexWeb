# Opus (UberSDR audio). Windows: vcpkg (VCPKG_DIR=.../installed/x64-windows)
# or a sibling ../opus; macOS: Homebrew; Linux: the system's.
win32 {
    DEFINES += _USE_MATH_DEFINES NOMINMAX
    isEmpty(VCPKG_DIR): VCPKG_DIR = $$(VCPKG_DIR)
    !isEmpty(VCPKG_DIR) {
        INCLUDEPATH += $$VCPKG_DIR/include $$VCPKG_DIR/include/opus
        LIBS += -L$$VCPKG_DIR/lib
    } else {
        INCLUDEPATH += ../../opus/include
    }
    LIBS += -lopus
}
macx {
    OPUS_DIR = $$system(brew --prefix opus 2>/dev/null)
    !isEmpty(OPUS_DIR) {
        INCLUDEPATH += $$OPUS_DIR/include $$OPUS_DIR/include/opus
        LIBS += -L$$OPUS_DIR/lib
    }
}
!win32: LIBS += -lopus
# Build number, as FlexWeb's (include/wfweb_version.h).
FLEXWEB_BUILD_NO = $$(FLEXWEB_BUILD)
!isEmpty(FLEXWEB_BUILD_NO): DEFINES += FLEXWEB_BUILD=\\\"$$FLEXWEB_BUILD_NO\\\"
