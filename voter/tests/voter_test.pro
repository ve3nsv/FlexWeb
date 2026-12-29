QT = core network websockets
CONFIG += c++17 console
CONFIG -= app_bundle
TARGET = voter_test
DEFINES += OUTSIDE_SPEEX RANDOM_PREFIX=wf
INCLUDEPATH += ../src ../../include ../../src/audio ../../src/audio/resampler
SOURCES += voter_test.cpp ../src/voteengine.cpp ../src/voterserver.cpp \
    ../../src/rxvoter.cpp ../../src/remoterx.cpp ../../src/remoterxprotocol.cpp \
    ../../src/logcategories.cpp ../../src/audio/resampler/resample.c
HEADERS += ../src/voteengine.h ../src/voterserver.h ../../include/remoterx.h
RESOURCES += ../voter.qrc
QMAKE_CXXFLAGS_RELEASE *= -O2
LIBS += -lopus
