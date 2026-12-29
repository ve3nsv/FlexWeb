# FlexWeb Receiver Voter - a standalone program that votes between online
# SDR receivers. The voter and the receiver clients are FlexWeb's own files,
# compiled from where they are: a fix there serves both programs.
QT = core network websockets
CONFIG += c++17 console
CONFIG -= app_bundle
TEMPLATE = app
TARGET = flexweb-voter
DEFINES += OUTSIDE_SPEEX RANDOM_PREFIX=wf QT_DEPRECATED_WARNINGS
equals(QT_ARCH, i386): DEFINES += USE_SSE USE_SSE2
INCLUDEPATH += src ../include ../src/audio ../src/audio/resampler
SOURCES += src/main.cpp src/voteengine.cpp src/voterserver.cpp \
    ../src/rxvoter.cpp ../src/remoterx.cpp ../src/remoterxprotocol.cpp \
    ../src/logcategories.cpp ../src/audio/resampler/resample.c
HEADERS += src/voteengine.h src/voterserver.h ../include/remoterx.h
RESOURCES += voter.qrc
QMAKE_CXXFLAGS_RELEASE -= -O1
QMAKE_CXXFLAGS_RELEASE *= -O2
win32 {
    INCLUDEPATH += ../../opus/include
    LIBS += -lopus
} else {
    LIBS += -lopus
}
OBJECTS_DIR = build
MOC_DIR = build
RCC_DIR = build
