QT = core network websockets
CONFIG += c++17 console
CONFIG -= app_bundle
TARGET = voter_test
DEFINES += OUTSIDE_SPEEX RANDOM_PREFIX=wf VOTER_TEST_DATA=\\\"$$PWD/data\\\"
INCLUDEPATH += ../src ../../include ../../src/audio ../../src/audio/resampler
SOURCES += voter_test.cpp ../src/voteengine.cpp ../src/voterserver.cpp ../src/rxsource.cpp ../src/directory.cpp \
    ../../src/rxvoter.cpp ../../src/remoterx.cpp ../../src/remoterxprotocol.cpp \
    ../../src/logcategories.cpp ../../src/audio/resampler/resample.c
HEADERS += ../src/voteengine.h ../src/voterserver.h ../src/rxsource.h ../src/directory.h ../../include/remoterx.h
# Noise reduction after the vote: FlexWeb's NNR (WDSP neural) and NR2, from where they are.
INCLUDEPATH += ../../resources/wdsp-nnr
SOURCES += ../src/nrworker.cpp ../../src/rxnr.cpp ../../src/nnrfilter.cpp ../../src/dsp/spectralnr.cpp \
    ../../resources/wdsp-nnr/nnr.c ../../resources/wdsp-nnr/nnet.c ../../resources/wdsp-nnr/nnio.c \
    ../../resources/wdsp-nnr/fftw_shim.c ../../resources/wdsp-nnr/nnr_model_0.c ../../resources/wdsp-nnr/nnr_model_1.c
HEADERS += ../src/nrworker.h
RESOURCES += ../voter.qrc
QMAKE_CXXFLAGS_RELEASE *= -O2
include(../opus.pri)
