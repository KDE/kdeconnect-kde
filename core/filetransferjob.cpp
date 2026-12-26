/*
 * SPDX-FileCopyrightText: 2013 Albert Vaca <albertvaka@gmail.com>
 * SPDX-FileCopyrightText: 2015 Aleix Pol i Gonzalez <aleixpol@kde.org>
 *
 * SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "filetransferjob.h"
#include "daemon.h"
#include <core_debug.h>

#include <QAbstractSocket>
#include <QDebug>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <qalgorithms.h>

#include <KFileUtils>
#include <KLocalizedString>

FileTransferJob::FileTransferJob(const NetworkPacket *np, const QUrl &destination)
    : KJob()
    , m_origin(np->payload())
    , m_reply(nullptr)
    , m_from(QStringLiteral("KDE Connect"))
    , m_destination(destination)
    , m_written(0)
    , m_size(np->payloadSize())
    , m_np(np)
    , m_autoRename(false)
{
    // m_origin can be null when the packet has no payload (e.g. an empty file): we still want to
    // go through the same job so it gets counted, auto-renamed and timestamped like any other file.
    // Disabled this assert: QBluetoothSocket doesn't report "->isReadable() == true" until it's connected
    // Q_ASSERT(m_origin->isReadable());
    if (m_destination.scheme().isEmpty()) {
        qCWarning(KDECONNECT_CORE) << "Destination QUrl" << m_destination << "lacks a scheme. Setting its scheme to 'file'.";
        m_destination.setScheme(QStringLiteral("file"));
    }

    setCapabilities(Killable);
    qCDebug(KDECONNECT_CORE) << "FileTransferJob Downloading payload to" << destination << "size:" << m_size;
}

void FileTransferJob::start()
{
    if (m_destination.isLocalFile() && QFile::exists(m_destination.toLocalFile())) {
        if (m_autoRename) {
            QFileInfo fileInfo(m_destination.toLocalFile());
            QString path = fileInfo.path();
            QString fileName = fileInfo.fileName();
            m_destination.setPath(path + QStringLiteral("/") + KFileUtils::suggestName(QUrl::fromLocalFile(path), fileName), QUrl::DecodedMode);
        } else {
            setError(2);
            setErrorText(i18n("Filename already present"));
            emitResult();
            return;
        }
    }
    QMetaObject::invokeMethod(this, "doStart", Qt::QueuedConnection);
    // qCDebug(KDECONNECT_CORE) << "FileTransferJob start";
}

void FileTransferJob::doStart()
{
    if (!m_origin) {
        // No payload to transfer (e.g. an empty file): just create the destination file.
        QFile file(m_destination.toLocalFile());
        if (!file.open(QIODevice::WriteOnly)) {
            setError(1);
            setErrorText(i18n("Could not create destination file: %1", m_destination.toLocalFile()));
        }
        emitResult();
        return;
    }

    if (m_origin->bytesAvailable())
        startTransfer();

    connect(m_origin.data(), &QIODevice::readyRead, this, &FileTransferJob::startTransfer);

    // If the payload connection fails before anything arrives, nothing else would end this job
    if (const auto socket = qobject_cast<QAbstractSocket *>(m_origin.data())) {
        const auto failIfNothingArrived = [this, socket] {
            if (!m_reply && !socket->bytesAvailable()) {
                qCDebug(KDECONNECT_CORE) << "Payload connection failed before any data arrived" << socket->error() << socket->errorString();
                setError(4);
                setErrorText(socket->errorString());
                emitResult();
            }
        };
        connect(socket, &QAbstractSocket::errorOccurred, this, failIfNothingArrived);
        if (socket->state() == QAbstractSocket::UnconnectedState) {
            failIfNothingArrived();
        }
    }
}

void FileTransferJob::startTransfer()
{
    // Don't put each ready read
    if (m_reply)
        return;

    setProcessedAmount(Bytes, 0);

    QNetworkRequest req(m_destination);
    if (m_size >= 0) {
        setTotalAmount(Bytes, m_size);
        req.setHeader(QNetworkRequest::ContentLengthHeader, m_size);
    }
    m_reply = Daemon::instance()->networkAccessManager()->put(req, m_origin.data());
    m_reply->setParent(this);

    connect(m_reply, &QNetworkReply::uploadProgress, this, [this](qint64 bytesSent, qint64 /*bytesTotal*/) {
        if (!m_timer.isValid())
            m_timer.start();
        setProcessedAmount(Bytes, bytesSent);

        const auto elapsed = m_timer.elapsed();
        if (elapsed > 0) {
            emitSpeed((1000 * bytesSent) / elapsed);
        }

        m_written = bytesSent;
    });
    connect(m_reply, &QNetworkReply::finished, this, &FileTransferJob::transferFinished);
}

void FileTransferJob::transferFinished()
{
    if (m_reply->error()) {
        qCDebug(KDECONNECT_CORE) << "Couldn't transfer the file successfully" << m_reply->error() << m_reply->errorString();
        setError(m_reply->error());
        setErrorText(m_reply->errorString());
    } else {
        // TODO: maybe hash-check the file?
        // A payload size of -1 means the sender does not know how much it is going to send,
        // and a sender can also announce less than it ends up sending, so only a file that
        // stops short of the announced size is an incomplete one.
        if (m_size >= 0 && m_written < m_size) {
            qCDebug(KDECONNECT_CORE) << "Received incomplete file (" << m_written << "/" << m_size << "bytes ), deleting";

            deleteDestinationFile();

            setError(3);
            setErrorText(i18n("Received incomplete file from: %1", m_from));
        } else {
            if (m_size >= 0 && m_written > m_size) {
                qCInfo(KDECONNECT_CORE) << "Received" << (m_written - m_size) << "bytes more than the announced" << m_size
                                        << "and keeping them, the sender announced a size it did not keep to";
            }
            qCDebug(KDECONNECT_CORE) << "Finished transfer" << m_destination;
        }
    }
    emitResult();
}

void FileTransferJob::deleteDestinationFile()
{
    if (m_destination.isLocalFile() && QFile::exists(m_destination.toLocalFile())) {
        QFile::remove(m_destination.toLocalFile());
    }
}

bool FileTransferJob::doKill()
{
    if (m_reply) {
        m_reply->close();
    }
    if (m_origin) {
        m_origin->close();
    }

    deleteDestinationFile();

    return true;
}

#include "moc_filetransferjob.cpp"
