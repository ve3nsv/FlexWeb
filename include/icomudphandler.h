#ifndef ICOMUDPHANDLER_H
#define ICOMUDPHANDLER_H


#include <QObject>
#include <QUdpSocket>
#include <QNetworkDatagram>
#include <QHostInfo>
#include <QTimer>
#include <QMutex>
#include <QDateTime>
#include <QByteArray>
#include <QVector>
#include <QMap>
#include <QUuid>

// Allow easy endian-ness conversions
#include <QtEndian>

// Needed for audio
#include <QBuffer>
#include <QThread>

#include <QDebug>

#include "packettypes.h"
#include "audiohandler.h"
#include "icomudpbase.h"
#include "icomudpcivdata.h"
#include "icomudpaudio.h"

#define audioLevelBufferSize (4)

// Class to handle the connection/disconnection of the radio.
class icomUdpHandler: public icomUdpBase
{
	Q_OBJECT

public:
    icomUdpHandler(udpPreferences prefs, audioSetup rxAudio, audioSetup txAudio);
    ~icomUdpHandler();

	bool streamOpened = false;
	bool loginSent = false;   // one login per connection (duplicate "I am ready" ignored)

	icomUdpCivData* civ = Q_NULLPTR;
	icomUdpAudio* audio = Q_NULLPTR;

	quint8 numRadios;
	QList<radio_cap_packet> radios;

public slots:
	void receiveDataFromUserToRig(QByteArray); // This slot will send data on to 
	void receiveFromCivStream(QByteArray);
	void receiveAudioData(const audioPacket &data);
	void receiveExternalTxAudio(const audioPacket &data);
	void changeLatency(quint16 value);
	void setVolume(quint8 value);
	void init();
	void setCurrentRadio(quint8 radio);
	// The CI-V frame that unkeys the rig, while it may be transmitting (empty
	// otherwise): first thing on the CI-V stream when a lost link is back.
	void setUnkeyFrame(QByteArray frame) { unkeyFrame = frame; }
    void getRxLevels(quint16 amplitudePeak, quint16 amplitudeRMS, quint16 latency, quint16 current, bool under, bool over);
    void getTxLevels(quint16 amplitudePeak, quint16 amplitudeRMS, quint16 latency, quint16 current, bool under, bool over);

signals:
	void linkState(bool up);   // the CI-V stream is open (true) / the session is lost (false)
	void haveDataFromPort(QByteArray data); // emit this when we have data, connect to rigcommander
	void haveAudioData(audioPacket data); // emit this when we have data, connect to rigcommander
    void haveNetworkError(errorType);
    void haveChangeLatency(quint16 value);
	void haveSetVolume(quint8 value);
	void haveNetworkStatus(networkStatus);
    void haveNetworkAudioLevels(networkAudioLevels);
    void haveBaudRate(quint32 baudrate);
    void haveCivAddress(quint8 civ);   // the chosen radio's CI-V address, from the server's radio list
	void requestRadioSelection(QList<radio_cap_packet> radios);
    void setRadioUsage(quint8, bool admin, quint8 busy, QString name, QString mac);

private:
	
	void sendAreYouThere();

	void dataReceived();

	void sendRequestStream();
	void sendLogin();
	void sendToken(uint8_t magic);

	// Audit 6.1 / 6.5: a lost session (nothing received for kLinkLostMs, or
	// the radio refused the token renewal) is closed and opened again here,
	// one login at a time, with growing waits. The commander and the queue
	// stay as they are; CI-V frames are dropped until the stream is open, so
	// nothing is keyed by a reconnect.
	static constexpr int kLinkLostMs = 10000;
	static constexpr int kLoginMs = 30000;     // login sent, streams still not open
	void startLink();
	void linkWatch();
	void reconnectLink(const QString& reason);
	void civReady();
	QTimer* linkTimer = Q_NULLPTR;
	QTimer* reconnectTimer = Q_NULLPTR;
	QElapsedTimer linkTick;        // the last linkWatch
	QElapsedTimer loginClock;      // since the login went out
	QElapsedTimer upClock;         // since the streams opened
	QElapsedTimer aytClock;        // since "Are you there" started
	qint64 aytNext = 5000;
	int reconnects = 0;            // in a row, for the wait
	bool everOpened = false;
	QByteArray unkeyFrame;

	bool gotA8ReplyID = false;
	bool gotAuthOK = false;

	bool sentPacketLogin = false;
	bool sentPacketConnect = false;
	bool sentPacketConnect2 = false;

	bool radioInUse = false;

	QString lanHost;        // as given, for the log
	QString wantRadio;      // [LAN] Radio / --lan-radio
	bool radioChosen = false;
	int pickRadio() const;
	quint16 controlPort;
	quint16 civPort;
	quint16 audioPort;

	quint16 civLocalPort;
	quint16 audioLocalPort;

	audioSetup rxSetup;
	audioSetup txSetup;

	quint16 reauthInterval = 60000;
	QString devName;
	QString compName;
	QString audioType;
	//QByteArray replyId;
	quint16 tokRequest;
	quint32 token;
	// These are for stream ident info.
	quint8 macaddress[8];
	quint8 guid[GUIDLEN];
	bool useGuid = false;
	QByteArray usernameEncoded;
	QByteArray passwordEncoded;

	QTimer* tokenTimer = Q_NULLPTR;
	QTimer* areYouThereTimer = Q_NULLPTR;

	bool highBandwidthConnection = false;
	quint8 civId = 0;
	bool civCrossWarned = false;   // receiveFromCivStream: another radio's CI-V on this stream
	quint16 rxSampleRates = 0;
	quint16 txSampleRates = 0;
    networkStatus status;
    bool splitWf = false;

    quint8 audioLevelsTxPeak[audioLevelBufferSize];
    quint8 audioLevelsRxPeak[audioLevelBufferSize];

    quint8 audioLevelsTxRMS[audioLevelBufferSize];
    quint8 audioLevelsRxRMS[audioLevelBufferSize];

    quint8 audioLevelsTxPosition = 0;
    quint8 audioLevelsRxPosition = 0;
    quint8 findMean(quint8 *d);
    quint8 findMax(quint8 *d);


};


#endif
