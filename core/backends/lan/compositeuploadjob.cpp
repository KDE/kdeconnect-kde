/**
 * SPDX-FileCopyrightText: 2018 Erik Duisters <e.duisters1@gmail.com>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "compositeuploadjob.h"
#include "lanlinkprovider.h"
#include "plugins/share/shareplugin.h"
#include <KJobTrackerInterface>
#include <KLocalizedString>
#include <core_debug.h>
#include <daemon.h>
#include <device.h>

CompositeUploadJob::CompositeUploadJob(Device *device, bool displayNotification)
    : KCompositeJob(device)
    , m_server(new Server(this))
    , m_socket(nullptr)
    , m_port(0)
    , m_device(device)
    , m_running(false)
    , m_timeout(this)
    , m_currentJobNum(1)
    , m_totalJobs(0)
    , m_currentJobSendPayloadSize(0)
    , m_totalSendPayloadSize(0)
    , m_totalPayloadSize(0)
    , m_currentJob(nullptr)
    , m_prevElapsedTime(0)
    , m_updatePacketPending(false)
{
    setCapabilities(Killable);

    m_timeout.setSingleShot(true);
    m_timeout.setInterval(30000);
    connect(&m_timeout, &QTimer::timeout, this, &CompositeUploadJob::timeoutTriggered);

    if (displayNotification) {
        Daemon::instance()->jobTracker()->registerJob(this);
    }
}

bool CompositeUploadJob::isRunning()
{
    return m_running;
}

void CompositeUploadJob::start()
{
    if (m_running) {
        qCWarning(KDECONNECT_CORE) << "CompositeUploadJob::start() - already running";
        return;
    }

    if (!hasSubjobs()) {
        qCWarning(KDECONNECT_CORE) << "CompositeUploadJob::start() - there are no subjobs to start";
        emitResult();
        return;
    }

    if (!startListening()) {
        return;
    }

    connect(m_server, &QTcpServer::newConnection, this, &CompositeUploadJob::newConnection);

    m_running = true;

    // Give SharePlugin some time to add subjobs
    QMetaObject::invokeMethod(this, "startNextSubJob", Qt::QueuedConnection);
}

bool CompositeUploadJob::startListening()
{
    m_port = MIN_PORT;
    while (!m_server->listen(QHostAddress::Any, m_port)) {
        m_port++;
        if (m_port > MAX_PORT) { // No ports available?
            qCWarning(KDECONNECT_CORE) << "CompositeUploadJob::startListening() - Error opening a port in range" << MIN_PORT << "-" << MAX_PORT;
            m_port = 0;
            setError(NoPortAvailable);
            setErrorText(i18n("Couldn't find an available port"));
            emitResult();
            return false;
        }
    }

    qCDebug(KDECONNECT_CORE) << "CompositeUploadJob::startListening() - listening on port: " << m_port;

    return true;
}

void CompositeUploadJob::startNextSubJob()
{
    if (!m_running) {
        return;
    }

    m_currentJob = qobject_cast<UploadJob *>(subjobs().at(0));
    m_currentJobSendPayloadSize = 0;
    emitDescription(m_currentJob->getNetworkPacket().get<QString>(QStringLiteral("filename")));

    connect(m_currentJob, &UploadJob::processedAmountChanged, this, &CompositeUploadJob::slotProcessedAmount);

    // Already done by KCompositeJob
    // connect(m_currentJob, &KJob::result, this, &CompositeUploadJob::slotResult);

    // The packet may have already been sent while the previous file was being transferred
    const bool alreadyAnnounced = (m_currentJob == m_announcedJob);
    m_announcedJob = nullptr;

    if (!alreadyAnnounced && !sendPacketFor(m_currentJob)) {
        m_running = false;
        setError(SendingNetworkPacketFailed);
        setErrorText(i18n("Failed to send packet to %1", m_device->name()));

        emitResult();
        return;
    }

    if (m_currentJob->getNetworkPacket().hasPayload()) {
        m_server->resumeAccepting();
        m_timeout.start();
        if (m_server->hasPendingConnections()) {
            // The receiver already connected for this file while the previous one was being sent
            newConnection();
        }
    } else {
        // Nothing to transfer for this file (e.g. it's empty), the subjob is already done.
        m_currentJob->start();
    }
}

bool CompositeUploadJob::sendPacketFor(UploadJob *job)
{
    // TODO: Create a copy of the networkpacket that can be re-injected if sending via lan fails?
    NetworkPacket np = job->getNetworkPacket();
    np.set<int>(QStringLiteral("numberOfFiles"), m_totalJobs);
    np.set<quint64>(QStringLiteral("totalPayloadSize"), m_totalPayloadSize);

    const bool hasPayload = np.hasPayload();
    // This packet is now just a header announcing the transfer to the other end: strip the payload
    // socket instead of mistaking it for a new file to enqueue.
    np.setPayload(nullptr, np.payloadSize());
    if (hasPayload) {
        np.setPayloadTransferInfo({{QStringLiteral("port"), m_port}});
    }

    return m_device->sendPacket(np);
}

void CompositeUploadJob::announceNextSubJob()
{
    // Announce the next file while the current one is being transferred, so the receiver already
    // has it queued (and can connect to us) by the time this transfer ends, instead of waiting for
    // a round trip. We don't accept that connection until startNextSubJob() resumes accepting,
    // so payloads are still sent one at a time and in order.
    if (subjobs().size() < 2) {
        return;
    }
    UploadJob *next = qobject_cast<UploadJob *>(subjobs().at(1));
    if (sendPacketFor(next)) {
        m_announcedJob = next;
    } // else startNextSubJob() will retry and report the error
}

void CompositeUploadJob::newConnection()
{
    if (!m_running) {
        return;
    }

    if (m_socket || !m_currentJob || !m_currentJob->getNetworkPacket().hasPayload()) {
        // The receiver connects as soon as a file is announced, and we announce the next file while
        // the current one is still being sent. Leave that connection pending until it's that file's
        // turn (startNextSubJob() picks it up), so it doesn't get mixed up with the current transfer.
        m_server->pauseAccepting();
        return;
    }

    m_socket = m_server->nextPendingConnection();
    // Note nextPendingConnection() resumes accepting, so this has to come after it
    m_server->pauseAccepting();

    if (!m_socket) {
        qCDebug(KDECONNECT_CORE) << "CompositeUploadJob::newConnection() - m_server->nextPendingConnection() returned a nullptr";
        return;
    }

    QSslSocket *socket = m_socket;
    m_currentJob->setSocket(socket);

    // Signals from the socket of a file that has already been sent (e.g. it being closed by the
    // receiver) must not affect the transfer of the next one, so check the socket is still current.
    connect(socket, &QSslSocket::disconnected, this, [socket]() {
        socket->close();
    });
    connect(socket, &QAbstractSocket::errorOccurred, this, [this, socket](QAbstractSocket::SocketError error) {
        if (socket != m_socket) {
            return;
        }
        qCDebug(KDECONNECT_CORE) << "Error in socket occurred" << error;
        // Do not close the socket because when android closes the socket (share is cancelled) closing the socket leads to a cyclic socketError and eventually a
        // segv
        setError(SocketError);
        emitResult();

        m_running = false;
    });
    connect(socket, &QSslSocket::sslErrors, this, [this, socket](const QList<QSslError> &errors) {
        if (socket != m_socket) {
            return;
        }
        qCDebug(KDECONNECT_CORE) << "Received ssl errors" << errors;
        socket->close();
        setError(SslError);
        emitResult();

        m_running = false;
    });
    connect(socket, &QSslSocket::encrypted, this, [this, socket]() {
        if (socket != m_socket) {
            return;
        }
        m_timeout.stop();
        if (!m_timer.isValid()) {
            m_timer.start();
        }

        m_currentJob->start();
        announceNextSubJob();
    });

    LanLinkProvider::enableKeepAlive(socket);
    LanLinkProvider::configureSslSocket(socket, m_device->id(), true);

    socket->startServerEncryption();
}

bool CompositeUploadJob::addSubjob(KJob *job)
{
    if (UploadJob *uploadJob = qobject_cast<UploadJob *>(job)) {
        const NetworkPacket &np = uploadJob->getNetworkPacket();

        m_totalJobs++;

        if (np.payloadSize() >= 0) {
            m_totalPayloadSize += np.payloadSize();
            setTotalAmount(Bytes, m_totalPayloadSize);
        }

        QString filename;
        QString filenameArg = QStringLiteral("filename");

        if (m_currentJob) {
            filename = m_currentJob->getNetworkPacket().get<QString>(filenameArg);
        } else {
            filename = np.get<QString>(filenameArg);
        }

        emitDescription(filename);

        if (m_running && m_currentJob && !m_updatePacketPending) {
            m_updatePacketPending = true;
            QMetaObject::invokeMethod(this, "sendUpdatePacket", Qt::QueuedConnection);
        }

        return KCompositeJob::addSubjob(job);
    } else {
        qCDebug(KDECONNECT_CORE) << "CompositeUploadJob::addSubjob() - you can only add UploadJob's, ignoring";
        return false;
    }
}

void CompositeUploadJob::sendUpdatePacket()
{
    m_updatePacketPending = false;

    NetworkPacket np(PACKET_TYPE_SHARE_REQUEST_UPDATE);
    np.set<int>(QStringLiteral("numberOfFiles"), m_totalJobs);
    np.set<quint64>(QStringLiteral("totalPayloadSize"), m_totalPayloadSize);

    m_device->sendPacket(np);
}

bool CompositeUploadJob::doKill()
{
    if (m_running) {
        m_running = false;
        m_timeout.stop();
        m_server->close();
        // The first subjob is only started from the event loop, so it may not be set yet
        return !m_currentJob || m_currentJob->stop();
    }

    return true;
}

void CompositeUploadJob::timeoutTriggered()
{
    if (!m_running) {
        return;
    }
    m_running = false;
    qCWarning(KDECONNECT_CORE) << "CompositeUploadJob::timeoutTriggered() - no connection received, closing port" << m_port;
    m_server->close();
    setError(ConnectionTimeoutError);
    setErrorText(i18n("Timeout waiting for receiver to connect"));
    emitResult();
}

void CompositeUploadJob::slotProcessedAmount(KJob * /*job*/, KJob::Unit unit, qulonglong amount)
{
    m_currentJobSendPayloadSize = amount;
    quint64 uploaded = m_totalSendPayloadSize + m_currentJobSendPayloadSize;

    if (uploaded == m_totalPayloadSize || m_prevElapsedTime == 0 || m_timer.elapsed() - m_prevElapsedTime >= 100) {
        m_prevElapsedTime = m_timer.elapsed();
        setProcessedAmount(unit, uploaded);

        const auto elapsed = m_timer.elapsed();
        if (elapsed > 0) {
            emitSpeed((1000 * uploaded) / elapsed);
        }
    }
}

void CompositeUploadJob::slotResult(KJob *job)
{
    // Copies job error and errorText and emits result if job is in error otherwise removes job from subjob list
    KCompositeJob::slotResult(job);

    if (error()) {
        // KCompositeJob::slotResult() already called emitResult() for us in this case.
        m_running = false;
        return;
    }

    if (!m_running) {
        return;
    }

    m_totalSendPayloadSize += m_currentJobSendPayloadSize;
    // The socket belonged to the finished subjob and gets deleted with it
    m_socket = nullptr;

    if (hasSubjobs()) {
        m_currentJobNum++;
        startNextSubJob();
    } else {
        // Mark as finished before emitting the result: a new file added right after this point
        // (e.g. from another share action) must start a new composite job rather than being
        // silently attached to this one, which has already stopped picking up new subjobs.
        m_running = false;
        emitResult();
    }
}

void CompositeUploadJob::emitDescription(const QString &currentFileName)
{
    Q_EMIT description(this, i18n("Sending to %1", m_device->name()), {i18n("File"), currentFileName}, {});

    setTotalAmount(Files, m_totalJobs);
    // KWidgetJobTracker only refreshes the "x / y files" label when the processed amount changes
    setProcessedAmount(Files, m_currentJobNum - 1);
    setProcessedAmount(Files, m_currentJobNum);
}

#include "moc_compositeuploadjob.cpp"
