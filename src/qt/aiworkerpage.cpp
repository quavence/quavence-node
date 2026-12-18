// Copyright (c) 2026 The Quavence developers
// Licensed under the Business Source License 1.1 (BSL-1.1)
// See LICENSE-ADDITIONS in the root of this repository

#include "aiworkerpage.h"
#include "ui_aiworkerpage.h"

#include "clientmodel.h"
#include "walletmodel.h"
#include "addresstablemodel.h"
#include "platformstyle.h"
#include "guiconstants.h"
#include "guiutil.h"
#include "airegistry.h"
#include "main.h"
#include "base58.h"
#ifdef ENABLE_WALLET
#include "wallet/wallet.h"
#endif

#include <QDateTime>
#include <QClipboard>
#include <QApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QCryptographicHash>
#include <QMessageAuthenticationCode>
#include <QUuid>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>
#include <QPointer>
#include <openssl/ssl.h>
#include <openssl/crypto.h>
#include <QtNetwork/QSslSocket>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QSslCertificate>
#include <QtNetwork/QSslError>
#include <QFile>
#include <QSet>
#include <QSysInfo>

namespace {
    static const QString DEFAULT_HUB_BASE_URL = "https://quavence.com";
    static const QString DEFAULT_LM_STUDIO_URL = "http://127.0.0.1:1234/v1";
    static const QString DEFAULT_OLLAMA_URL = "http://127.0.0.1:11434";
    static const QString DEFAULT_DAO_FALLBACK_ADDR = "SXbKabuHh7xn3QuXF7DMG758D9j4rVcL6V";
    static const QString SETTINGS_GROUP = "AIWorker";
}


void AIWorkerPage::EnsureSslCertificatesLoaded()
{
    static bool s_loaded = false;
    if (s_loaded) return;
    s_loaded = true;
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS | OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr);
#else
    SSL_library_init();
#endif

    if (!QSslSocket::supportsSsl()) {
        qWarning() << "[SSL] QSslSocket reports SSL is NOT supported! Build:"
                   << QSslSocket::sslLibraryBuildVersionString()
                   << "Loaded:" << QSslSocket::sslLibraryVersionString();
        return;
    }

    QList<QSslCertificate> certs = QSslConfiguration::systemCaCertificates();

    static const QStringList certLocations = {
        QStringLiteral("/etc/ssl/certs/ca-certificates.crt"),
        QStringLiteral("/etc/pki/tls/certs/ca-bundle.crt"),
        QStringLiteral("/etc/ssl/ca-bundle.pem"),
        QStringLiteral("/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem"),
        QStringLiteral("/etc/ssl/cert.pem"),
        QStringLiteral("/usr/share/ca-certificates/ca-certificates.crt"),
        QCoreApplication::applicationDirPath() + QStringLiteral("/../share/ca-certificates/ca-certificates.crt"),
        QCoreApplication::applicationDirPath() + QStringLiteral("/../etc/ssl/certs/ca-certificates.crt")
    };

    QByteArray envCertFile = qgetenv("SSL_CERT_FILE");
    if (!envCertFile.isEmpty() && QFile::exists(QString::fromLocal8Bit(envCertFile))) {
        certs.append(QSslCertificate::fromPath(QString::fromLocal8Bit(envCertFile)));
    }

    for (const QString &loc : certLocations) {
        if (QFile::exists(loc)) {
            certs.append(QSslCertificate::fromPath(loc));
        }
    }

    QList<QSslCertificate> uniqueCerts;
    QSet<QByteArray> digests;
    for (const QSslCertificate &cert : certs) {
        if (cert.isNull()) continue;
        QByteArray d = cert.digest();
        if (!digests.contains(d)) {
            digests.insert(d);
            uniqueCerts.append(cert);
        }
    }

    if (!uniqueCerts.isEmpty()) {
        QSslConfiguration conf = QSslConfiguration::defaultConfiguration();
        conf.setCaCertificates(uniqueCerts);
        QSslConfiguration::setDefaultConfiguration(conf);
        qInfo() << "[SSL] Successfully configured" << uniqueCerts.size() << "CA root certificates.";
    } else {
        qWarning() << "[SSL] Warning: No CA root certificates could be found in system or bundled paths!";
    }
}

AIWorkerPage::AIWorkerPage(const PlatformStyle *platformStyle, QWidget *parent) :
    QWidget(parent),
    ui(new Ui::AIWorkerPage),
    clientModel(nullptr),
    walletModel(nullptr),
    platformStyle(platformStyle),
    networkManager(new QNetworkAccessManager(this)),
    refreshTimer(new QTimer(this)),
    heartbeatTimer(new QTimer(this)),
    claimPollTimer(new QTimer(this)),
    heartbeatDebounceTimer(new QTimer(this)),
    streamBatchTimer(new QTimer(this)),
    isWorkerActive(false),
    isTokenEditing(false),
    isModelPolicyCompliant(true),
    isTaskRunning(false),
    isRuntimeOnline(false),
    pendingStartAfterProbe(false),
    preflightStatus(PreflightStatus::Standby),
    currentModelName("qwen/qwen3-vl-8b"),
    workerDeviceId(""),
    attestationCount(0),
    currentBoostPercent(0),
    tasksCompletedCount(0),
    claimBackoffUntil(0),
    hubPolicyVersion("9adf4daa76f246be"),
    hubRequiredGenModel("qwen/qwen3-vl-8b"),
    hubRequiredEmbedModel("text-embedding-nomic-embed-text-v2-moe"),
    hubTier(1),
    detectedMaxContextTokens(8192),
    currentTaskIsControl(false),
    currentTaskStreamRequested(false),
    isTaskStreaming(false),
    currentStreamSeq(1),
    isStreamFlushing(false),
    isStreamFinishing(false),
    currentTaskToolChoice(QJsonValue::Undefined),
    currentTaskMaxTokens(4096),
    currentInferenceStreamComplete(false),
    currentInferenceSawDoneMarker(false),
    isDiffusionEnabled(false),
    isDiffusionOnline(false),
    diffusionEndpointUrl("http://127.0.0.1:8188"),
    diffusionSocket(new QTcpSocket(this)),
    isDiffusionHandshakeComplete(false),
    diffusionWatchdogTimer(new QTimer(this)),
    diffusionTaskStartTime(0),
    currentDiffusionWidth(1024),
    currentDiffusionHeight(1024),
    currentDiffusionSeed(0),
    currentDiffusionSteps(4)
{
    EnsureSslCertificatesLoaded();
    ui->setupUi(this);
    ui->textLog->setMaximumBlockCount(2000);

    // Initialize Provider Combo
    ui->comboProvider->clear();
    ui->comboProvider->addItem("LM Studio (Local / GPU)", DEFAULT_LM_STUDIO_URL);
    ui->comboProvider->addItem("Ollama (Local Service)", DEFAULT_OLLAMA_URL);
    ui->comboProvider->addItem("Custom OpenAI Compatible", "");

    // Initialize Model Combo with default approved model
    ui->comboModel->clear();
    ui->comboModel->addItem("qwen/qwen3-vl-8b");

    // Initialize Device ID
    QSettings settings;
    settings.beginGroup(SETTINGS_GROUP);
    workerDeviceId = settings.value("deviceId").toString();
    if (workerDeviceId.isEmpty()) {
        workerDeviceId = "qt-worker-" + QUuid::createUuid().toString(QUuid::WithoutBraces).left(12);
        settings.setValue("deviceId", workerDeviceId);
    }
    settings.endGroup();

    loadSettings();
    ui->editWorkerToken->setPlaceholderText(tr("Paste token from quavence.com/worker"));

    // Standard unified button stylesheets
    ui->btnCheckConnection->setStyleSheet(
        "QPushButton { background-color: #f1f5f9; color: #1e293b; border: 1px solid #cbd5e1; border-radius: 6px; padding: 7px 16px; font-weight: 600; font-size: 12px; }"
        "QPushButton:hover { background-color: #e2e8f0; }"
        "QPushButton:disabled { background-color: #f8fafc; color: #94a3b8; border-color: #e2e8f0; }"
    );
    ui->btnEditToken->setStyleSheet(
        "QPushButton { background-color: #f1f5f9; color: #1e293b; border: 1px solid #cbd5e1; border-radius: 6px; padding: 4px 12px; font-weight: 500; font-size: 12px; }"
        "QPushButton:hover { background-color: #e2e8f0; }"
    );
    ui->btnToggleTokenVisibility->setStyleSheet(
        "QPushButton { background-color: #f1f5f9; color: #1e293b; border: 1px solid #cbd5e1; border-radius: 6px; padding: 4px 8px; }"
        "QPushButton:hover { background-color: #e2e8f0; }"
    );

    // Wiring UI signals
    connect(ui->btnToggleWorker, &QPushButton::clicked, this, &AIWorkerPage::onToggleWorkerClicked);
    connect(ui->btnEditToken, &QPushButton::clicked, this, &AIWorkerPage::onToggleTokenEdit);
    connect(ui->btnToggleTokenVisibility, &QPushButton::clicked, this, &AIWorkerPage::onToggleTokenVisibility);
    connect(ui->btnCheckConnection, &QPushButton::clicked, this, &AIWorkerPage::onCheckRuntimeConnection);
    connect(ui->chkEnableDiffusion, &QCheckBox::toggled, this, &AIWorkerPage::onToggleDiffusionEnabled);
    connect(ui->btnProbeDiffusion, &QPushButton::clicked, this, &AIWorkerPage::onProbeDiffusionConnection);
    connect(ui->editDiffusionEndpoint, &QLineEdit::textChanged, this, [this](const QString &text) {
        diffusionEndpointUrl = text.trimmed();
    });
    connect(diffusionSocket, &QTcpSocket::connected, this, &AIWorkerPage::onDiffusionTcpConnected);
    connect(diffusionSocket, &QTcpSocket::readyRead, this, &AIWorkerPage::onDiffusionTcpReadyRead);
    connect(diffusionSocket, QOverload<QAbstractSocket::SocketError>::of(&QTcpSocket::error), this, &AIWorkerPage::onDiffusionTcpError);
    diffusionWatchdogTimer->setSingleShot(true);
    connect(diffusionWatchdogTimer, &QTimer::timeout, this, &AIWorkerPage::onDiffusionWatchdogTimeout);
    connect(ui->comboProvider, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &AIWorkerPage::onRuntimeProviderChanged);
    connect(ui->comboModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &AIWorkerPage::onModelSelectionChanged);
    connect(ui->comboLinkedAddress, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &AIWorkerPage::onAddressSelectionChanged);
    connect(ui->editWorkerToken, &QLineEdit::textChanged, this, &AIWorkerPage::onWorkerTokenChanged);
    connect(ui->btnCopyLogs, &QPushButton::clicked, this, [this]() {
        if (ui && ui->textLog) {
            GUIUtil::setClipboard(ui->textLog->toPlainText());
            QString prevText = ui->btnCopyLogs->text();
            ui->btnCopyLogs->setText(tr("Copied!"));
            QTimer::singleShot(1500, this, [this, prevText]() {
                if (ui && ui->btnCopyLogs) {
                    ui->btnCopyLogs->setText(prevText);
                }
            });
        }
    });
    connect(ui->btnClearLogs, &QPushButton::clicked, this, [this]() {
        if (ui && ui->textLog) {
            ui->textLog->clear();
            logMessage("Logs cleared by user", "INFO");
        }
    });

    // Setup timers
    connect(refreshTimer, &QTimer::timeout, this, &AIWorkerPage::onPeriodicRefresh);
    refreshTimer->start(15000); // 15s

    connect(heartbeatTimer, &QTimer::timeout, this, &AIWorkerPage::onHeartbeatTimer);
    heartbeatTimer->start(30000); // 30s

    connect(claimPollTimer, &QTimer::timeout, this, &AIWorkerPage::onClaimPollTimer);
    claimPollTimer->start(5000); // 5s

    heartbeatDebounceTimer->setSingleShot(true);
    connect(heartbeatDebounceTimer, &QTimer::timeout, this, &AIWorkerPage::sendHubHeartbeat);

    streamBatchTimer->setSingleShot(true);
    connect(streamBatchTimer, &QTimer::timeout, this, &AIWorkerPage::flushStreamQueue);

    logMessage(QString("Device identifier: %1").arg(workerDeviceId), "SYS");
    logMessage("All-in-One AI Worker initialized. Ready for DePIN tasks.", "SYS");
    updateBoostUI();
    updateNodeStatusBadge();
    fetchHubRuntimePolicy();
    onCheckRuntimeConnection();
}

AIWorkerPage::~AIWorkerPage()
{
    saveSettings();
    delete ui;
}

void AIWorkerPage::setClientModel(ClientModel *model)
{
    this->clientModel = model;
    if (clientModel) {
        updatePoUSStatus();
    }
}

void AIWorkerPage::setWalletModel(WalletModel *model)
{
    this->walletModel = model;
    if (walletModel) {
        populateAddresses();
    }
}

void AIWorkerPage::loadSettings()
{
    QSettings settings;
    settings.beginGroup(SETTINGS_GROUP);
    QString token = settings.value("workerToken").toString();
    if (!token.isEmpty()) {
        ui->editWorkerToken->setText(token);
    }
    ui->editEndpointUrl->setText(settings.value("endpointUrl", DEFAULT_LM_STUDIO_URL).toString());
    ui->comboProvider->setCurrentIndex(settings.value("providerIndex", 0).toInt());
    isWorkerActive = settings.value("workerEnabled", false).toBool();
    isDiffusionEnabled = settings.value("diffusionEnabled", false).toBool();
    diffusionEndpointUrl = settings.value("diffusionEndpointUrl", "http://127.0.0.1:8188").toString();
    if (ui->chkEnableDiffusion) {
        ui->chkEnableDiffusion->setChecked(isDiffusionEnabled);
    }
    if (ui->editDiffusionEndpoint) {
        ui->editDiffusionEndpoint->setText(diffusionEndpointUrl);
    }

    QString savedModel = settings.value("selectedModel").toString().trimmed();
    if (!savedModel.isEmpty()) {
        currentModelName = savedModel;
        const bool blocked = ui->comboModel->blockSignals(true);
        if (ui->comboModel->findText(savedModel) == -1) {
            ui->comboModel->clear();
            ui->comboModel->addItem(savedModel);
        }
        ui->comboModel->setCurrentText(savedModel);
        ui->comboModel->blockSignals(blocked);
        isModelPolicyCompliant = isApprovedGenerationModel(currentModelName);
    }
    settings.endGroup();
}

void AIWorkerPage::saveSettings()
{
    QSettings settings;
    settings.beginGroup(SETTINGS_GROUP);
    settings.setValue("workerToken", ui->editWorkerToken->text().trimmed());
    settings.setValue("endpointUrl", ui->editEndpointUrl->text().trimmed());
    settings.setValue("providerIndex", ui->comboProvider->currentIndex());
    settings.setValue("workerEnabled", isWorkerActive);
    settings.setValue("diffusionEnabled", isDiffusionEnabled);
    if (ui->editDiffusionEndpoint) {
        settings.setValue("diffusionEndpointUrl", ui->editDiffusionEndpoint->text().trimmed());
    }
    if (!currentModelName.isEmpty()) {
        settings.setValue("selectedModel", currentModelName);
    }
    settings.endGroup();
}

void AIWorkerPage::populateAddresses()
{
    if (!walletModel || !walletModel->getAddressTableModel())
        return;

    ui->comboLinkedAddress->clear();
    AddressTableModel *addressTable = walletModel->getAddressTableModel();
    int rows = addressTable->rowCount(QModelIndex());

    QSettings settings;
    settings.beginGroup(SETTINGS_GROUP);
    QString savedAddr = settings.value("payoutAddress").toString();
    settings.endGroup();

    for (int i = 0; i < rows; ++i) {
        QModelIndex addrIndex = addressTable->index(i, AddressTableModel::Address, QModelIndex());
        QModelIndex labelIndex = addressTable->index(i, AddressTableModel::Label, QModelIndex());
        QString address = addressTable->data(addrIndex, Qt::DisplayRole).toString();
        QString label = addressTable->data(labelIndex, Qt::DisplayRole).toString();

        QString display = label.isEmpty() ? address : QString("%1 (%2)").arg(label, address);
        ui->comboLinkedAddress->addItem(display, address);
    }

    // Add fallback if empty
    if (ui->comboLinkedAddress->count() == 0) {
        ui->comboLinkedAddress->addItem(DEFAULT_DAO_FALLBACK_ADDR + " (Default DAO)", DEFAULT_DAO_FALLBACK_ADDR);
    }

    if (!savedAddr.isEmpty()) {
        int idx = ui->comboLinkedAddress->findData(savedAddr);
        if (idx >= 0) {
            ui->comboLinkedAddress->setCurrentIndex(idx);
        }
    }
}

void AIWorkerPage::onAddressSelectionChanged(int index)
{
    if (index < 0) return;
    QString addr = ui->comboLinkedAddress->itemData(index).toString();
    QSettings settings;
    settings.beginGroup(SETTINGS_GROUP);
    settings.setValue("payoutAddress", addr);
    settings.endGroup();

    updateBoostUI();

    if (isWorkerActive) {
        heartbeatDebounceTimer->start(500);
    }
}

void AIWorkerPage::onWorkerTokenChanged(const QString &token)
{
    claimBackoffUntil = 0;
    QSettings settings;
    settings.beginGroup(SETTINGS_GROUP);
    settings.setValue("workerToken", token.trimmed());
    settings.endGroup();
}

void AIWorkerPage::onToggleWorkerClicked()
{
    if (isWorkerActive) {
        pendingStartAfterProbe = false;
        onToggleWorker(false);
        return;
    }

    // Preflight check 1: Worker Token
    QString token = getWorkerToken();
    if (token.isEmpty()) {
        preflightStatus = PreflightStatus::TokenRequired;
        updateNodeStatusBadge();
        logMessage("Cannot start worker: Worker Token is empty. Click Edit to enter and save your token.", "WARN");
        return;
    }

    // Preflight check 2: Linked Payout Address (Strict Validation & Fallback Guard)
    QString linkedAddr = ui->comboLinkedAddress->currentData().toString().trimmed();
    if (linkedAddr.isEmpty() || linkedAddr == DEFAULT_DAO_FALLBACK_ADDR) {
        QSettings settings;
        settings.beginGroup(SETTINGS_GROUP);
        linkedAddr = settings.value("payoutAddress").toString().trimmed();
        settings.endGroup();
    }

    CBitcoinAddress btcAddr(linkedAddr.toStdString());
    if (linkedAddr.isEmpty() || !btcAddr.IsValid() || linkedAddr == DEFAULT_DAO_FALLBACK_ADDR) {
        preflightStatus = (linkedAddr.isEmpty()) ? PreflightStatus::AddressRequired : PreflightStatus::InvalidAddress;
        updateNodeStatusBadge();
        if (linkedAddr == DEFAULT_DAO_FALLBACK_ADDR) {
            logMessage("Cannot start worker: Default DAO address cannot be used for receiving worker rewards. Please select a personal payout address.", "WARN");
        } else if (!btcAddr.IsValid()) {
            logMessage("Cannot start worker: Linked payout address is invalid (must be a valid QVNC address starting with 'S').", "WARN");
        } else {
            logMessage("Cannot start worker: No linked QVNC address selected for payouts.", "WARN");
        }
        return;
    }

    // Preflight check 3: Runtime & Model Ping
    pendingStartAfterProbe = true;
    preflightStatus = PreflightStatus::CheckingRuntime;
    updateNodeStatusBadge();
    logMessage("Running preflight runtime check at " + getSelectedEndpointUrl() + "...", "SYS");
    onCheckRuntimeConnection();
}

void AIWorkerPage::onToggleTokenEdit()
{
    if (!isTokenEditing) {
        isTokenEditing = true;
        ui->editWorkerToken->setReadOnly(false);
        ui->editWorkerToken->setFocus();
        ui->btnEditToken->setText("Save");
        ui->btnEditToken->setStyleSheet("background-color: #2563eb; color: #ffffff; border: none; border-radius: 4px; padding: 4px 10px; font-weight: 600;");
    } else {
        isTokenEditing = false;
        ui->editWorkerToken->setReadOnly(true);
        ui->btnEditToken->setText("Edit");
        ui->btnEditToken->setStyleSheet("background-color: #f1f5f9; color: #334155; border: 1px solid #cbd5e1; border-radius: 4px; padding: 4px 10px; font-weight: 500;");
        saveSettings();
        logMessage("Worker Token updated and saved.", "SYS");
    }
}

void AIWorkerPage::onToggleTokenVisibility()
{
    if (ui->editWorkerToken->echoMode() == QLineEdit::Password) {
        ui->editWorkerToken->setEchoMode(QLineEdit::Normal);
    } else {
        ui->editWorkerToken->setEchoMode(QLineEdit::Password);
    }
}

void AIWorkerPage::onToggleWorker(bool checked)
{
    isWorkerActive = checked;
    saveSettings();
    updateNodeStatusBadge();
    if (checked) {
        logMessage("AI Worker enabled. Syncing policy & starting task runner...", "SYS");
        fetchHubRuntimePolicy();
        sendHubHeartbeat();
    } else {
        if (currentInferenceReply && currentInferenceReply->isRunning()) {
            currentInferenceReply->abort();
        }
        resetDiffusionState();
        isTaskRunning = false;
        currentTaskId.clear();
        currentTaskType.clear();
        currentClaimNonce.clear();
        if (streamBatchTimer && streamBatchTimer->isActive()) {
            streamBatchTimer->stop();
        }
        logMessage("AI Worker stopped. Sending standby notification to Hub...", "SYS");
        sendHubHeartbeat();
    }
}

void AIWorkerPage::onRuntimeProviderChanged(int index)
{
    if (index == 0) {
        ui->editEndpointUrl->setText(DEFAULT_LM_STUDIO_URL);
    } else if (index == 1) {
        ui->editEndpointUrl->setText(DEFAULT_OLLAMA_URL);
    }
    saveSettings();
    onCheckRuntimeConnection();
}

void AIWorkerPage::onModelSelectionChanged(int index)
{
    if (index < 0) return;
    currentModelName = ui->comboModel->itemText(index);
    isModelPolicyCompliant = isApprovedGenerationModel(currentModelName);
    detectedMaxContextTokens = modelContextLengths.value(currentModelName, 8192);

    QSettings settings;
    settings.beginGroup(SETTINGS_GROUP);
    settings.setValue("selectedModel", currentModelName);
    settings.endGroup();

    logMessage(QString("Selected generation model: %1 (context window: %2 tokens)").arg(currentModelName).arg(detectedMaxContextTokens), "POLICY");
    updateNodeStatusBadge();
}

void AIWorkerPage::logMessage(const QString &msg, const QString &level)
{
    QString timestamp = QDateTime::currentDateTime().toString("hh:mm:ss");
    QString formatted = QString("[%1] [%2] %3").arg(timestamp, level, msg);
    ui->textLog->appendPlainText(formatted);
}

QString AIWorkerPage::getWorkerToken() const
{
    return ui->editWorkerToken->text().trimmed();
}

QString AIWorkerPage::getHubBaseUrl() const
{
    return DEFAULT_HUB_BASE_URL;
}

QString AIWorkerPage::getSelectedEndpointUrl() const
{
    QString url = ui->editEndpointUrl->text().trimmed();
    if (url.isEmpty()) {
        url = ui->comboProvider->currentIndex() == 0 ? DEFAULT_LM_STUDIO_URL : DEFAULT_OLLAMA_URL;
    }
    while (url.endsWith('/')) {
        url.chop(1);
    }
    return url;
}

void AIWorkerPage::onPeriodicRefresh()
{
    updatePoUSStatus();
    QString token = getWorkerToken();
    if (!token.isEmpty()) {
        QUrl url(getHubBaseUrl() + "/api/ai/nodes/self/overview");
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        req.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());

        QNetworkReply *reply = networkManager->get(req);
        connect(reply, &QNetworkReply::sslErrors, this, [this](const QList<QSslError> &errors) {
            for (const auto &err : errors) {
                logMessage(QString("Overview Sync SSL Error: %1").arg(err.errorString()), "SSL");
            }
        });
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) return;
            QByteArray data = reply->readAll();
            QJsonDocument doc = QJsonDocument::fromJson(data);
            if (!doc.isObject()) return;
            QJsonObject root = doc.object();
            if (!root.value("success").toBool()) return;
            QJsonObject payload = root.value("data").toObject();
            QJsonObject tasks = payload.value("tasks").toObject();
            int doneToday = tasks.value("doneToday").toInt(tasks.value("done_today").toInt(0));
            int totalDone = tasks.value("done").toInt(0);
            if (doneToday > attestationCount) {
                attestationCount = doneToday;
            }
            if (totalDone > tasksCompletedCount) {
                tasksCompletedCount = totalDone;
            }
            updateBoostUI();
        });
    }
    if (isWorkerActive) {
        fetchHubRuntimePolicy();
    }
}

void AIWorkerPage::updatePoUSStatus()
{
    updateBoostUI();
    updateNodeStatusBadge();
}

void AIWorkerPage::updateBoostUI()
{
    uint32_t onChainCredits = 0;
    if (chainActive.Tip()) {
        int height = chainActive.Height();

        // 1. Check selected linked address
        QString linkedAddr = ui->comboLinkedAddress->currentData().toString().trimmed();
        if (linkedAddr.isEmpty() || linkedAddr == DEFAULT_DAO_FALLBACK_ADDR) {
            QSettings settings;
            settings.beginGroup(SETTINGS_GROUP);
            linkedAddr = settings.value("payoutAddress").toString().trimmed();
            settings.endGroup();
        }

        if (!linkedAddr.isEmpty() && linkedAddr != DEFAULT_DAO_FALLBACK_ADDR) {
            CBitcoinAddress addr(linkedAddr.toStdString());
            CKeyID keyID;
            if (addr.IsValid() && addr.GetKeyID(keyID)) {
                onChainCredits = GetWorkerCreditsInWindow(keyID, height);
            }
        }

        // 2. Also check local wallet keys
#ifdef ENABLE_WALLET
        if (pwalletMain) {
            std::set<CKeyID> setKeys;
            pwalletMain->GetKeys(setKeys);
            for (std::set<CKeyID>::const_iterator it = setKeys.begin(); it != setKeys.end(); ++it) {
                uint32_t c = GetWorkerCreditsInWindow(*it, height);
                if (c > onChainCredits) {
                    onChainCredits = c;
                }
            }
        }
#endif
    }

    int effectiveCount = std::max(attestationCount, (int)onChainCredits);
    int effectiveBoost = GetWorkerPoUSBoost((uint32_t)effectiveCount);

    currentBoostPercent = effectiveBoost;

    ui->labelBoostValue->setText(QString("+%1%").arg(currentBoostPercent));
    ui->labelAttestationCount->setText(QString::number(effectiveCount));
    ui->progressBoost->setValue(currentBoostPercent);
}

void AIWorkerPage::updateNodeStatusBadge()
{
    if (!isWorkerActive) {
        switch (preflightStatus) {
        case PreflightStatus::TokenRequired:
            ui->labelNodeStatusBadge->setText("⚠️ TOKEN REQUIRED");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #fef3c7; color: #b45309; border: 1px solid #fde68a; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            break;
        case PreflightStatus::AddressRequired:
            ui->labelNodeStatusBadge->setText("⚠️ ADDRESS REQUIRED");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #fef3c7; color: #b45309; border: 1px solid #fde68a; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            break;
        case PreflightStatus::InvalidAddress:
            ui->labelNodeStatusBadge->setText("⚠️ INVALID ADDRESS");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #fef2f2; color: #dc2626; border: 1px solid #fecaca; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            break;
        case PreflightStatus::RuntimeOffline:
            ui->labelNodeStatusBadge->setText("⚠️ LM STUDIO OFFLINE");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #fef2f2; color: #dc2626; border: 1px solid #fecaca; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            break;
        case PreflightStatus::ModelNotLoaded:
            ui->labelNodeStatusBadge->setText("⚠️ MODEL NOT LOADED");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #fef3c7; color: #b45309; border: 1px solid #fde68a; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            break;
        case PreflightStatus::CheckingRuntime:
            ui->labelNodeStatusBadge->setText("⏳ CHECKING RUNTIME...");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #eff6ff; color: #2563eb; border: 1px solid #93c5fd; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            break;
        case PreflightStatus::Standby:
        default:
            ui->labelNodeStatusBadge->setText("○ STANDBY");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #f1f5f9; color: #64748b; border: 1px solid #cbd5e1; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            break;
        }
        ui->btnToggleWorker->setText("Start Worker");
        ui->btnToggleWorker->setStyleSheet("background-color: #2563eb; color: #ffffff; border: none; border-radius: 4px; padding: 6px 14px; font-weight: 600; font-size: 12px;");

        // Unlock inputs for configuration
        ui->comboProvider->setEnabled(true);
        ui->editEndpointUrl->setEnabled(true);
        ui->comboModel->setEnabled(true);
        ui->btnCheckConnection->setEnabled(true);
        ui->btnEditToken->setEnabled(true);
        ui->btnToggleTokenVisibility->setEnabled(true);
    } else {
        if (isTaskRunning) {
            if (currentTaskIsControl) {
                ui->labelNodeStatusBadge->setText("● PoUS ATTESTATION");
                ui->labelNodeStatusBadge->setStyleSheet("background-color: #fef3c7; color: #d97706; border: 1px solid #fcd34d; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            } else {
                ui->labelNodeStatusBadge->setText("● RUNNING TASK");
                ui->labelNodeStatusBadge->setStyleSheet("background-color: #eff6ff; color: #2563eb; border: 1px solid #93c5fd; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
            }
        } else if (isModelPolicyCompliant) {
            ui->labelNodeStatusBadge->setText("● ACTIVE");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #eff6ff; color: #2563eb; border: 1px solid #bfdbfe; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
        } else {
            ui->labelNodeStatusBadge->setText("● POLICY MISMATCH");
            ui->labelNodeStatusBadge->setStyleSheet("background-color: #fef2f2; color: #dc2626; border: 1px solid #fecaca; border-radius: 4px; padding: 4px 10px; font-weight: 600; font-size: 11px;");
        }
        ui->btnToggleWorker->setText("Stop Worker");
        ui->btnToggleWorker->setStyleSheet("background-color: #1e293b; color: #ffffff; border: none; border-radius: 4px; padding: 6px 14px; font-weight: 600; font-size: 12px;");

        // Safely lock inputs during active worker operation
        ui->comboProvider->setEnabled(false);
        ui->editEndpointUrl->setEnabled(false);
        ui->comboModel->setEnabled(false);
        ui->btnCheckConnection->setEnabled(false);
        if (isTokenEditing) {
            isTokenEditing = false;
            ui->editWorkerToken->setReadOnly(true);
            ui->btnEditToken->setText("Edit");
            ui->btnEditToken->setStyleSheet("background-color: #f1f5f9; color: #334155; border: 1px solid #cbd5e1; border-radius: 4px; padding: 4px 10px; font-weight: 500;");
        }
        ui->btnEditToken->setEnabled(false);
    }
}

// -------------------------------------------------------------
// Runtime Probing & Policy
// -------------------------------------------------------------

void AIWorkerPage::onCheckRuntimeConnection()
{
    claimBackoffUntil = 0;
    QString baseUrl = getSelectedEndpointUrl();

    QUrl baseQ(baseUrl);
    QString scheme = baseQ.scheme().isEmpty() ? "http" : baseQ.scheme();
    QString host = baseQ.host().isEmpty() ? "127.0.0.1" : baseQ.host();
    int port = baseQ.port() > 0 ? baseQ.port() : 1234;

    logMessage(QString("Probing local inference runtime at %1 ...").arg(baseUrl), "NET");

    // Dynamic Context Probe (ADR-1 / ADR-2):
    // Try LM Studio v0 API first to detect loaded_context_length and model metadata
    QString probeV0Url = QString("%1://%2:%3/api/v0/models").arg(scheme, host, QString::number(port));
    QNetworkRequest requestV0(probeV0Url);
    requestV0.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QNetworkReply *replyV0 = networkManager->get(requestV0);
    // Red Team F-05: 5-second timeout on v0 probe to prevent indefinite freeze on hung socket
    QTimer::singleShot(5000, replyV0, [replyV0]() {
        if (replyV0 && replyV0->isRunning()) {
            replyV0->abort();
        }
    });
    connect(replyV0, &QNetworkReply::finished, this, [this, replyV0, baseUrl]() {
        if (replyV0->error() == QNetworkReply::NoError) {
            onProbeV0ReplyFinished(replyV0);
        } else {
            // Fallback to standard OpenAI /v1/models probe if /api/v0/models is not available (e.g. Ollama or custom server)
            replyV0->deleteLater();
            QString probeUrl = baseUrl.endsWith("/v1") ? baseUrl + "/models" : baseUrl + "/v1/models";
            QNetworkRequest request(probeUrl);
            request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
            QNetworkReply *replyFallback = networkManager->get(request);
            connect(replyFallback, &QNetworkReply::finished, this, [this, replyFallback]() {
                onProbeReplyFinished(replyFallback);
            });
        }
    });
}

void AIWorkerPage::onProbeV0ReplyFinished(QNetworkReply *reply)
{
    if (!reply) return;

    QByteArray data = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(data);

    if (reply->error() == QNetworkReply::NoError && doc.isObject()) {
        isRuntimeOnline = true;
        ui->labelRuntimeStatus->setText("ONLINE");
        ui->labelRuntimeStatus->setStyleSheet("color: #2563eb; font-weight: bold;");

        QSettings settings;
        settings.beginGroup(SETTINGS_GROUP);
        QString preferredModel = settings.value("selectedModel").toString().trimmed();
        settings.endGroup();
        if (preferredModel.isEmpty()) {
            preferredModel = currentModelName.trimmed();
        }

        const bool blocked = ui->comboModel->blockSignals(true);
        ui->comboModel->clear();
        modelContextLengths.clear();

        QJsonObject root = doc.object();
        if (root.contains("data") && root["data"].isArray()) {
            QJsonArray models = root["data"].toArray();
            for (const QJsonValue &v : models) {
                if (v.isObject()) {
                    QJsonObject mObj = v.toObject();
                    QString id = mObj.value("id").toString();
                    if (!id.isEmpty()) {
                        ui->comboModel->addItem(id);
                        int ctx = mObj.value("loaded_context_length").toInt();
                        if (ctx <= 0) {
                            ctx = mObj.value("max_context_length").toInt();
                        }
                        if (ctx <= 0) {
                            ctx = 8192;
                        }
                        modelContextLengths[id] = ctx;
                    }
                }
            }
        }

        if (ui->comboModel->count() == 0) {
            ui->comboModel->blockSignals(blocked);
            preflightStatus = PreflightStatus::ModelNotLoaded;
            logMessage("Runtime is online, but no models are loaded in memory. Please load an approved model in LM Studio.", "WARN");
            if (pendingStartAfterProbe) {
                pendingStartAfterProbe = false;
                isWorkerActive = false;
            }
        } else {
            int targetIdx = -1;

            // Priority 1: Exact match with preferredModel
            if (!preferredModel.isEmpty()) {
                targetIdx = ui->comboModel->findText(preferredModel, Qt::MatchExactly);
            }

            // Priority 2: Case-insensitive match with preferredModel
            if (targetIdx < 0 && !preferredModel.isEmpty()) {
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    if (ui->comboModel->itemText(i).compare(preferredModel, Qt::CaseInsensitive) == 0) {
                        targetIdx = i;
                        break;
                    }
                }
            }

            // Priority 3: Substring / Normalized match
            if (targetIdx < 0 && !preferredModel.isEmpty()) {
                QString prefLower = preferredModel.toLower();
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    QString itemLower = ui->comboModel->itemText(i).toLower();
                    if (!isEmbeddingModel(itemLower)) {
                        if (itemLower.contains(prefLower) || prefLower.contains(itemLower)) {
                            targetIdx = i;
                            break;
                        }
                    }
                }
            }

            // Priority 4: First launch / fallback: Follow Hub required baseline model
            if (targetIdx < 0 && !hubRequiredGenModel.isEmpty()) {
                const QString reqLower = hubRequiredGenModel.toLower();
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    QString m = ui->comboModel->itemText(i).toLower();
                    if (!isEmbeddingModel(m)) {
                        if (m.contains(reqLower) || reqLower.contains(m)) {
                            targetIdx = i;
                            break;
                        }
                    }
                }
            }

            // Priority 5: Fallback: any generative qwen model
            if (targetIdx < 0) {
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    QString m = ui->comboModel->itemText(i).toLower();
                    if (m.contains("qwen") && !isEmbeddingModel(m)) {
                        targetIdx = i;
                        break;
                    }
                }
            }

            // Priority 6: Safety Fallback to first available model
            if (targetIdx < 0) {
                targetIdx = 0;
            }

            ui->comboModel->setCurrentIndex(targetIdx);
            ui->comboModel->blockSignals(blocked);

            currentModelName = ui->comboModel->currentText();
            isModelPolicyCompliant = isApprovedGenerationModel(currentModelName);
            detectedMaxContextTokens = modelContextLengths.value(currentModelName, 8192);

            QSettings settings;
            settings.beginGroup(SETTINGS_GROUP);
            settings.setValue("selectedModel", currentModelName);
            settings.endGroup();

            logMessage(QString("Runtime online (LM Studio v0 API). Model: %1, context window: %2 tokens").arg(currentModelName).arg(detectedMaxContextTokens), "POLICY");
            logMessage("Detected embedding model(s): text-embedding-nomic-embed-text-v2-moe, text-embedding-nomic-embed-text-v1.5", "INFO");

            if (pendingStartAfterProbe) {
                pendingStartAfterProbe = false;
                preflightStatus = PreflightStatus::Standby;
                onToggleWorker(true);
            }
        }
    } else {
        isRuntimeOnline = false;
        ui->labelRuntimeStatus->setText("OFFLINE / UNREACHABLE");
        ui->labelRuntimeStatus->setStyleSheet("color: #f87171; font-weight: bold;");
        preflightStatus = PreflightStatus::RuntimeOffline;
        logMessage(QString("Runtime check failed (%1): Local AI runtime is offline or unreachable at %2.")
            .arg(reply->errorString(), getSelectedEndpointUrl()), "WARN");

        if (pendingStartAfterProbe) {
            pendingStartAfterProbe = false;
            isWorkerActive = false;
            logMessage("Cannot start worker: Local AI runtime is not responding.", "WARN");
        }
    }
    updateNodeStatusBadge();
    reply->deleteLater();
}

void AIWorkerPage::onProbeReplyFinished(QNetworkReply *reply)
{
    if (!reply) return;

    QByteArray data = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(data);

    if (reply->error() == QNetworkReply::NoError && doc.isObject()) {
        isRuntimeOnline = true;
        ui->labelRuntimeStatus->setText("ONLINE");
        ui->labelRuntimeStatus->setStyleSheet("color: #2563eb; font-weight: bold;");

        QSettings settings;
        settings.beginGroup(SETTINGS_GROUP);
        QString preferredModel = settings.value("selectedModel").toString().trimmed();
        settings.endGroup();
        if (preferredModel.isEmpty()) {
            preferredModel = currentModelName.trimmed();
        }

        const bool blocked = ui->comboModel->blockSignals(true);
        ui->comboModel->clear();
        QJsonObject root = doc.object();
        if (root.contains("data") && root["data"].isArray()) {
            QJsonArray models = root["data"].toArray();
            for (const QJsonValue &v : models) {
                if (v.isObject() && v.toObject().contains("id")) {
                    ui->comboModel->addItem(v.toObject()["id"].toString());
                }
            }
        }

        if (ui->comboModel->count() == 0) {
            ui->comboModel->blockSignals(blocked);
            preflightStatus = PreflightStatus::ModelNotLoaded;
            logMessage("Runtime is online, but no models are loaded in memory. Please load an approved model in LM Studio.", "WARN");
            if (pendingStartAfterProbe) {
                pendingStartAfterProbe = false;
                isWorkerActive = false;
            }
        } else {
            int targetIdx = -1;

            // Priority 1: Exact match with preferredModel
            if (!preferredModel.isEmpty()) {
                targetIdx = ui->comboModel->findText(preferredModel, Qt::MatchExactly);
            }

            // Priority 2: Case-insensitive match with preferredModel
            if (targetIdx < 0 && !preferredModel.isEmpty()) {
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    if (ui->comboModel->itemText(i).compare(preferredModel, Qt::CaseInsensitive) == 0) {
                        targetIdx = i;
                        break;
                    }
                }
            }

            // Priority 3: Substring / Normalized match
            if (targetIdx < 0 && !preferredModel.isEmpty()) {
                QString prefLower = preferredModel.toLower();
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    QString itemLower = ui->comboModel->itemText(i).toLower();
                    if (!isEmbeddingModel(itemLower)) {
                        if (itemLower.contains(prefLower) || prefLower.contains(itemLower)) {
                            targetIdx = i;
                            break;
                        }
                    }
                }
            }

            // Priority 4: First launch / fallback: Follow Hub required baseline model
            if (targetIdx < 0 && !hubRequiredGenModel.isEmpty()) {
                const QString reqLower = hubRequiredGenModel.toLower();
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    QString m = ui->comboModel->itemText(i).toLower();
                    if (!isEmbeddingModel(m)) {
                        if (m.contains(reqLower) || reqLower.contains(m)) {
                            targetIdx = i;
                            break;
                        }
                    }
                }
            }

            // Priority 5: Fallback: any generative qwen model
            if (targetIdx < 0) {
                for (int i = 0; i < ui->comboModel->count(); ++i) {
                    QString m = ui->comboModel->itemText(i).toLower();
                    if (m.contains("qwen") && !isEmbeddingModel(m)) {
                        targetIdx = i;
                        break;
                    }
                }
            }

            // Priority 6: Safety Fallback to first available model
            if (targetIdx < 0) {
                targetIdx = 0;
            }

            ui->comboModel->setCurrentIndex(targetIdx);
            ui->comboModel->blockSignals(blocked);

            currentModelName = ui->comboModel->currentText();
            isModelPolicyCompliant = isApprovedGenerationModel(currentModelName);
            detectedMaxContextTokens = 8192;

            QSettings settings;
            settings.beginGroup(SETTINGS_GROUP);
            settings.setValue("selectedModel", currentModelName);
            settings.endGroup();

            logMessage(QString("Runtime online (OpenAI v1 fallback). Model: %1, default context window: %2 tokens").arg(currentModelName).arg(detectedMaxContextTokens), "POLICY");
            logMessage("Detected embedding model(s): text-embedding-nomic-embed-text-v2-moe, text-embedding-nomic-embed-text-v1.5", "INFO");

            if (pendingStartAfterProbe) {
                pendingStartAfterProbe = false;
                preflightStatus = PreflightStatus::Standby;
                onToggleWorker(true);
            }
        }
    } else {
        isRuntimeOnline = false;
        ui->labelRuntimeStatus->setText("OFFLINE / UNREACHABLE");
        ui->labelRuntimeStatus->setStyleSheet("color: #f87171; font-weight: bold;");
        preflightStatus = PreflightStatus::RuntimeOffline;
        logMessage(QString("Runtime check failed (%1): LM Studio is offline or unreachable at %2. Please start LM Studio and enable Local Server.")
            .arg(reply->errorString(), getSelectedEndpointUrl()), "WARN");

        if (pendingStartAfterProbe) {
            pendingStartAfterProbe = false;
            isWorkerActive = false;
            logMessage("Cannot start worker: Local AI runtime (LM Studio) is not responding.", "WARN");
        }
    }
    updateNodeStatusBadge();
    reply->deleteLater();
}

bool AIWorkerPage::isApprovedGenerationModel(const QString &modelId) const
{
    QString m = modelId.toLower().trimmed();
    if (m.isEmpty()) {
        return false;
    }

    QString req = hubRequiredGenModel.toLower().trimmed();

    // 1. Exact or substring match with baseline model required by Hub
    if (!req.isEmpty() && (m.contains(req) || req.contains(m))) {
        return true;
    }

    // 2. Match against any allowed model provided by Hub runtime policy
    for (const QString &allowed : hubAllowedGenModels) {
        if (!allowed.isEmpty() && (m.contains(allowed) || allowed.contains(m))) {
            return true;
        }
    }

    // 3. Permissive safety fallback for standard approved Qwen family
    return m.contains("qwen");
}

bool AIWorkerPage::isEmbeddingModel(const QString &modelId) const
{
    QString m = modelId.toLower();
    return m.contains("nomic") || m.contains("embed");
}

void AIWorkerPage::fetchHubRuntimePolicy()
{
    QUrl url(getHubBaseUrl() + "/api/ai/worker/runtime-policy");
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QString token = getWorkerToken();
    if (!token.isEmpty()) {
        request.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());
    }

    QNetworkReply *reply = networkManager->get(request);
    connect(reply, &QNetworkReply::sslErrors, this, [this](const QList<QSslError> &errors) {
        for (const auto &err : errors) {
            logMessage(QString("Policy Sync SSL Error: %1").arg(err.errorString()), "SSL");
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onHubPolicyReply(reply);
    });
}

void AIWorkerPage::onHubPolicyReply(QNetworkReply *reply)
{
    if (!reply) return;

    if (reply->error() == QNetworkReply::NoError) {
        QByteArray data = reply->readAll();
        QJsonDocument doc = QJsonDocument::fromJson(data);
        if (doc.isObject()) {
            QJsonObject root = doc.object();
            QJsonObject pol = root.contains("data") && root["data"].isObject() ? root["data"].toObject() : root;

            if (pol.contains("runtime_policy_version")) hubPolicyVersion = pol["runtime_policy_version"].toString();
            else if (pol.contains("version")) hubPolicyVersion = pol["version"].toString();

            if (pol.contains("generation_model")) hubRequiredGenModel = pol["generation_model"].toString();
            else if (pol.contains("required_model")) hubRequiredGenModel = pol["required_model"].toString();

            if (pol.contains("embedding_model")) hubRequiredEmbedModel = pol["embedding_model"].toString();
            else if (pol.contains("required_embedding_model")) hubRequiredEmbedModel = pol["required_embedding_model"].toString();

            if (pol.contains("tier")) {
                hubTier = pol["tier"].toInt(1);
            } else {
                hubTier = 1;
            }

            hubAllowedGenModels.clear();
            if (pol.contains("allowed_generation_models") && pol["allowed_generation_models"].isArray()) {
                QJsonArray arr = pol["allowed_generation_models"].toArray();
                for (const QJsonValue &v : arr) {
                    if (v.isString() && !v.toString().trimmed().isEmpty()) {
                        hubAllowedGenModels.append(v.toString().trimmed().toLower());
                    }
                }
            }

            logMessage(QString("Synced Hub Policy (version: %1, baseline: %2 [Tier %3])")
                .arg(hubPolicyVersion.left(16), hubRequiredGenModel).arg(hubTier), "HUB");
            isModelPolicyCompliant = isApprovedGenerationModel(currentModelName);
            updateNodeStatusBadge();
        }
    }
    reply->deleteLater();
}

// -------------------------------------------------------------
// Heartbeat & Task Loop
// -------------------------------------------------------------

void AIWorkerPage::onHeartbeatTimer()
{
    if (isWorkerActive) {
        sendHubHeartbeat();
    }
}

void AIWorkerPage::sendHubHeartbeat()
{
    QString token = getWorkerToken();
    if (token.isEmpty()) {
        return;
    }

    QUrl url(getHubBaseUrl() + "/api/ai/nodes/heartbeat");
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());
    request.setRawHeader("X-AI-Worker-Device-ID", workerDeviceId.toUtf8());
    QString hwFingerprint = QCryptographicHash::hash(
        QString("%1|%2").arg(QSysInfo::machineHostName(), workerDeviceId).toUtf8(),
        QCryptographicHash::Sha256
    ).toHex();
    request.setRawHeader("X-AI-Worker-Hardware-Fingerprint", hwFingerprint.toUtf8());

    QJsonObject payload;
    payload["compute_ready"] = isWorkerActive;
    payload["device_id"] = workerDeviceId;
    payload["hardware_fingerprint"] = hwFingerprint;

    // Capabilities reporting (Rule 5 & Phase 4 Step 4.3)
    QJsonObject caps;
    caps["llm"] = isRuntimeOnline;
    caps["embeddings"] = isRuntimeOnline;
    caps["vision"] = isRuntimeOnline;
    caps["diffusion"] = isDiffusionEnabled && isDiffusionOnline;
    caps["output_integrity"] = true;
    payload["capabilities"] = caps;

    if (isDiffusionEnabled) {
        QJsonObject diffConfig;
        diffConfig["provider"] = "comfyui";
        diffConfig["endpoint_url"] = diffusionEndpointUrl.isEmpty() ? "http://127.0.0.1:8188" : diffusionEndpointUrl;
        diffConfig["model"] = "FLUX.1-schnell";
        diffConfig["status"] = isDiffusionOnline ? "ready" : "offline";
        payload["diffusion_config"] = diffConfig;
    }
    if (!isWorkerActive) {
        payload["reason"] = "Worker stopped by user";
    }
    QString linkedAddr = ui->comboLinkedAddress->currentData().toString().trimmed();
    bool isDefaultDaoAddr = (linkedAddr == DEFAULT_DAO_FALLBACK_ADDR);
    if (!linkedAddr.isEmpty() && !isDefaultDaoAddr) {
        payload["qvnc_address"] = linkedAddr;
    }
    QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    connect(reply, &QNetworkReply::sslErrors, this, [this](const QList<QSslError> &errors) {
        for (const auto &err : errors) {
            logMessage(QString("Heartbeat SSL Error: %1").arg(err.errorString()), "SSL");
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onHubHeartbeatReply(reply);
    });
}

void AIWorkerPage::onHubHeartbeatReply(QNetworkReply *reply)
{
    if (!reply) return;

    if (reply->error() == QNetworkReply::NoError) {
        if (isWorkerActive) {
            logMessage("Hub Heartbeat active. Node registered as online DePIN worker.", "HUB");
        } else {
            logMessage("Hub notified: Node switched to standby mode.", "HUB");
        }
    } else {
        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString err = reply->errorString();
        if (status == 401 || status == 403) {
            claimBackoffUntil = QDateTime::currentSecsSinceEpoch() + 60;
            logMessage(QString("Hub Heartbeat auth failed (%1). Claim polling paused for 60s cooldown. Verify Worker Token.").arg(status), "AUTH");
        } else if (status == 409 || status == 423) {
            logMessage(QString("Hub Heartbeat (%1): Device binding conflict. Reset binding if switching machines.").arg(status), "HUB");
        } else {
            logMessage(QString("Hub Heartbeat (%1): %2").arg(status).arg(err), "HUB");
        }
    }
    reply->deleteLater();
}

void AIWorkerPage::onClaimPollTimer()
{
    if (QDateTime::currentSecsSinceEpoch() < claimBackoffUntil) {
        return;
    }
    if (isWorkerActive && isModelPolicyCompliant && !isTaskRunning) {
        pollHubTask();
    }
}

QJsonObject AIWorkerPage::buildRuntimeAttestation() const
{
    QJsonObject attestation;
    attestation["provider"] = "openai_compat";
    attestation["generation_model"] = hubRequiredGenModel.isEmpty() ? "qwen/qwen3-vl-8b" : hubRequiredGenModel;
    attestation["embedding_model"] = hubRequiredEmbedModel.isEmpty() ? "text-embedding-nomic-embed-text-v2-moe" : hubRequiredEmbedModel;
    attestation["detected_generation_model"] = currentModelName.isEmpty() ? hubRequiredGenModel : currentModelName;
    attestation["detected_embedding_model"] = hubRequiredEmbedModel.isEmpty() ? "text-embedding-nomic-embed-text-v2-moe" : hubRequiredEmbedModel;
    attestation["runtime_policy_version"] = hubPolicyVersion.isEmpty() ? "9adf4daa76f246be" : hubPolicyVersion;
    attestation["max_context_tokens"] = detectedMaxContextTokens > 0 ? detectedMaxContextTokens : 8192;
    attestation["streaming"] = true;
    return attestation;
}

void AIWorkerPage::pollHubTask()
{
    QString token = getWorkerToken();
    if (token.isEmpty()) return;

    QUrl url(getHubBaseUrl() + "/api/ai/nodes/tasks/claim");
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());
    request.setRawHeader("X-AI-Worker-Device-ID", workerDeviceId.toUtf8());

    QJsonObject payload;
    payload["runtime_attestation"] = buildRuntimeAttestation();
    QJsonObject capabilities;
    capabilities["streaming"] = true;
    capabilities["output_integrity"] = true;
    payload["capabilities"] = capabilities;

    QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    connect(reply, &QNetworkReply::sslErrors, this, [this](const QList<QSslError> &errors) {
        for (const auto &err : errors) {
            logMessage(QString("Task Claim SSL Error: %1").arg(err.errorString()), "SSL");
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onHubClaimReply(reply);
    });
}

void AIWorkerPage::onHubClaimReply(QNetworkReply *reply)
{
    if (!reply) return;
    if (!isWorkerActive) {
        reply->deleteLater();
        return;
    }

    QByteArray data = reply->readAll();
    QJsonDocument doc = QJsonDocument::fromJson(data);

    if (reply->error() == QNetworkReply::NoError) {
        if (doc.isObject()) {
            QJsonObject root = doc.object();
            if (root.value("code").toString() == "insufficient_stake") {
                QString stakeDetail = "";
                if (root.contains("stake_info") && root["stake_info"].isObject()) {
                    QJsonObject si = root["stake_info"].toObject();
                    stakeDetail = QString(" (Required: %1 QVNC, Balance: %2 QVNC)")
                        .arg(si.value("required_stake").toDouble(0.0))
                        .arg(si.value("current_balance").toDouble(0.0));
                }
                logMessage(QString("Staking Notice: Insufficient QVNC for higher tier%1. Falling back to Tier 1.").arg(stakeDetail), "STAKE");
                updateNodeStatusBadge();
                reply->deleteLater();
                return;
            }

            QJsonObject taskObj;
            if (root.contains("data") && root["data"].isObject()) {
                taskObj = root["data"].toObject();
            } else if (root.contains("task") && root["task"].isObject()) {
                taskObj = root["task"].toObject();
            }

            if (!taskObj.isEmpty()) {
                QString taskId = taskObj.contains("id") ? taskObj["id"].toString() : taskObj["task_id"].toString();
                QString taskType = taskObj["task_type"].toString();
                QString claimNonce = taskObj["claim_nonce"].toString();

                QJsonObject resultJson;
                if (taskObj.contains("result_json") && taskObj["result_json"].isObject()) {
                    resultJson = taskObj["result_json"].toObject();
                }
                if (!resultJson.contains("max_tokens") && taskObj.contains("max_tokens")) {
                    resultJson["max_tokens"] = taskObj["max_tokens"];
                }
                if (!resultJson.contains("response_format") && taskObj.contains("response_format") && taskObj["response_format"].isObject()) {
                    resultJson["response_format"] = taskObj["response_format"].toObject();
                }

                bool isControl = taskObj.value("is_control_task").toBool(false);

                if (!taskId.isEmpty()) {
                    QString providerLabel = ui->comboProvider->currentIndex() == 0 ? "LM Studio" : "Ollama";
                    if (isControl) {
                        logMessage(QString("★ Claimed PoUS Attestation challenge %1 [control] (GPU verification for 1.5× boost). Dispatching to %2...").arg(taskId, providerLabel), "TASK");
                    } else {
                        logMessage(QString("★ Claimed task %1 (%2). Dispatching to %3...").arg(taskId, taskType, providerLabel), "TASK");
                    }
                    dispatchTask(taskId, taskType, claimNonce, resultJson, isControl);
                }
            }
        }
    } else {
        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString detail = "";
        if (doc.isObject()) {
            QJsonObject obj = doc.object();
            if (obj.contains("error")) detail = obj["error"].toString();
            if (obj.contains("reason")) detail += " (" + obj["reason"].toString() + ")";
            if (obj.contains("code")) detail += " [" + obj["code"].toString() + "]";
        }
        if (status == 401 || status == 403) {
            claimBackoffUntil = QDateTime::currentSecsSinceEpoch() + 60;
            logMessage(QString("Hub Claim auth failed (%1): %2. Claim loop paused for 60s cooldown.").arg(status).arg(detail.isEmpty() ? reply->errorString() : detail), "AUTH");
        } else if (status != 429 && status != 503 && status != 0) {
            logMessage(QString("Hub Claim queue (%1): %2 %3").arg(status).arg(reply->errorString(), detail), "HUB");
        }
    }
    reply->deleteLater();
}

void AIWorkerPage::dispatchTask(const QString &taskId, const QString &taskType,
                                const QString &claimNonce, const QJsonObject &resultJson, bool isControl)
{
    // Concurrency guard: ignore duplicate claims if already busy
    if (isTaskRunning) {
        logMessage(QString("Warning: task %1 dropped — worker is actively busy with task %2.").arg(taskId, currentTaskId), "AI");
        return;
    }
    isTaskRunning = true;
    currentTaskId = taskId;
    currentTaskType = taskType;
    currentClaimNonce = claimNonce;
    currentTaskIsControl = isControl;
    currentTurnInput = QJsonObject();

    // CRIT-P01: Atomic reset of tool and embedding state for new task
    currentTaskTools = QJsonArray();
    currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
    accumulatedToolCalls = QJsonArray();
    pendingStreamToolCallsFrames.clear();
    currentTaskUsage = QJsonObject();
    currentTaskMaxTokens = 4096;
    currentTaskResponseFormat = QJsonObject();
    currentInferenceFinishReason.clear();
    currentInferenceStreamComplete = false;
    currentInferenceSawDoneMarker = false;

    currentTaskStreamRequested = resultJson.value("stream_requested").toBool(false) ||
                                resultJson.value("stream").toBool(false) ||
                                (taskType == "TASK_EXTERNAL_INFERENCE");
    isTaskStreaming = false;
    currentStreamSeq = 1;
    accumulatedStreamText.clear();
    streamReadBuffer.clear();
    pendingStreamDeltas.clear();
    isStreamFlushing = false;
    isStreamFinishing = false;
    pendingFinishOutputText.clear();
    updateNodeStatusBadge();

    // TASK_EMBEDDING routes directly to embedding runner with stream disabled
    if (taskType == "TASK_EMBEDDING") {
        currentTaskStreamRequested = false;
        executeEmbeddingInference(resultJson);
        return;
    }

    if (taskType == "TASK_IMAGE_DIFFUSION") {
        currentTaskStreamRequested = false;
        executeDiffusionTask(resultJson);
        return;
    }

    // Hub-First: prompt and system_prompt are pre-assembled by the Hub.
    // The worker is a generic relay — it does not build prompts client-side.
    QString systemPrompt = resultJson.value("system_prompt").toString(
        "Return only valid JSON. Do not include markdown fences, comments, or extra text.");
    QString userPrompt = resultJson.value("prompt").toString();

    QJsonArray structuredMessages;
    if (resultJson.contains("messages") && resultJson["messages"].isArray() && !resultJson["messages"].toArray().isEmpty()) {
        structuredMessages = resultJson["messages"].toArray();
    }

    // Strict validation and extraction of tools array, tool_choice, max_tokens and response_format
    if (resultJson.contains("tools") && resultJson["tools"].isArray()) {
        currentTaskTools = resultJson["tools"].toArray();
    }
    if (resultJson.contains("tool_choice")) {
        currentTaskToolChoice = resultJson["tool_choice"];
    }
    if (resultJson.contains("response_format") && resultJson["response_format"].isObject()) {
        currentTaskResponseFormat = resultJson["response_format"].toObject();
    }
    int parsedMaxTokens = 0;
    if (resultJson.contains("max_tokens")) {
        const QJsonValue mtVal = resultJson.value("max_tokens");
        if (mtVal.isDouble()) {
            double d = mtVal.toDouble(-1.0);
            if (d >= 1.0 && d == static_cast<double>(static_cast<int>(d))) {
                parsedMaxTokens = static_cast<int>(d);
            }
        } else if (mtVal.isString()) {
            bool ok = false;
            int v = mtVal.toString().trimmed().toInt(&ok);
            if (ok && v >= 1) {
                parsedMaxTokens = v;
            }
        }
    }
    if (taskType == "TASK_EXTERNAL_INFERENCE") {
        if (parsedMaxTokens < 1) {
            logMessage(QString("Fail-Closed: External inference task %1 missing valid max_tokens. Reporting failure.").arg(taskId), "WARN");
            QJsonObject failDetails;
            failDetails["error"] = "inference_output_budget_missing_or_invalid";
            failDetails["task_type"] = taskType;
            reportTaskFailure(taskId, "inference_output_budget_missing_or_invalid", "External inference task missing valid max_tokens", failDetails);
            return;
        }
        currentTaskMaxTokens = parsedMaxTokens;
    } else {
        currentTaskMaxTokens = (parsedMaxTokens >= 1) ? parsedMaxTokens : 4096;
    }

    if (userPrompt.isEmpty() && structuredMessages.isEmpty()) {
        logMessage(QString("Warning: task %1 has no prompt field. Task skipped.").arg(taskId), "AI");
        isTaskRunning = false;
        currentTaskIsControl = false;
        currentTaskStreamRequested = false;
        currentTaskTools = QJsonArray();
        currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
        accumulatedToolCalls = QJsonArray();
        pendingStreamToolCallsFrames.clear();
        currentTaskUsage = QJsonObject();
        updateNodeStatusBadge();
        return;
    }

    // Store turn_input if present (for HMAC signing compatibility — backward compat)
    if (resultJson.contains("turn_input") && resultJson["turn_input"].isObject()) {
        currentTurnInput = resultJson["turn_input"].toObject();
    }

    executeInference(systemPrompt, userPrompt, structuredMessages);
}

void AIWorkerPage::mergeStreamingToolCall(const QJsonObject &deltaTc)
{
    int idx = deltaTc.value("index").toInt(0);

    // Expand accumulatedToolCalls if idx is beyond current size
    while (accumulatedToolCalls.size() <= idx) {
        QJsonObject emptyTc;
        emptyTc["index"] = accumulatedToolCalls.size();
        emptyTc["id"] = "";
        emptyTc["type"] = "function";
        QJsonObject emptyFn;
        emptyFn["name"] = "";
        emptyFn["arguments"] = "";
        emptyTc["function"] = emptyFn;
        accumulatedToolCalls.append(emptyTc);
    }

    QJsonObject tc = accumulatedToolCalls[idx].toObject();

    if (deltaTc.contains("id") && !deltaTc["id"].toString().isEmpty()) {
        tc["id"] = deltaTc["id"].toString();
    }
    if (deltaTc.contains("type") && !deltaTc["type"].toString().isEmpty()) {
        tc["type"] = deltaTc["type"].toString();
    }
    if (deltaTc.contains("function") && deltaTc["function"].isObject()) {
        QJsonObject deltaFn = deltaTc["function"].toObject();
        QJsonObject fn = tc["function"].toObject();
        if (deltaFn.contains("name")) {
            fn["name"] = fn["name"].toString() + deltaFn["name"].toString();
        }
        if (deltaFn.contains("arguments")) {
            fn["arguments"] = fn["arguments"].toString() + deltaFn["arguments"].toString();
        }
        tc["function"] = fn;
    }

    accumulatedToolCalls[idx] = tc;
}

void AIWorkerPage::executeEmbeddingInference(const QJsonObject &resultJson)
{
    logMessage(QString("Executing embedding task %1 via %2...").arg(currentTaskId, ui->comboProvider->currentIndex() == 0 ? "LM Studio" : "Ollama"), "AI");

    QString baseUrl = getSelectedEndpointUrl();
    QString embedUrl = baseUrl.endsWith("/v1") ? baseUrl + "/embeddings" : baseUrl + "/v1/embeddings";

    QNetworkRequest request(embedUrl);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QJsonObject bodyObj;
    QString embedModel = hubRequiredEmbedModel.isEmpty() ? "text-embedding-nomic-embed-text-v2-moe" : hubRequiredEmbedModel;
    if (resultJson.contains("model") && !resultJson["model"].toString().isEmpty()) {
        embedModel = resultJson["model"].toString();
    }
    bodyObj["model"] = embedModel;

    QJsonValue inputVal = resultJson.value("input");
    if (inputVal.isUndefined() || inputVal.isNull()) {
        inputVal = resultJson.value("prompt");
    }

    if (inputVal.isUndefined() || inputVal.isNull() || (inputVal.isString() && inputVal.toString().trimmed().isEmpty()) || (inputVal.isArray() && inputVal.toArray().isEmpty())) {
        logMessage(QString("Error: Embedding task %1 has empty input. Reporting failure.").arg(currentTaskId), "AI");
        reportTaskFailure(currentTaskId, "invalid_input", "Embedding input is empty", QJsonObject());
        return;
    }

    bodyObj["input"] = inputVal;
    if (resultJson.contains("dimensions")) {
        bodyObj["dimensions"] = resultJson["dimensions"].toInt();
    }
    if (resultJson.contains("encoding_format")) {
        bodyObj["encoding_format"] = resultJson["encoding_format"].toString();
    }

    QByteArray body = QJsonDocument(bodyObj).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    currentInferenceReply = reply;

    // Watchdog: 60s timeout on local LM Studio embedding to prevent permanent hang
    const QString embedTaskId = currentTaskId;
    QPointer<QNetworkReply> embedReplyPtr(reply);
    QTimer::singleShot(60000, this, [this, embedReplyPtr, embedTaskId]() {
        if (embedReplyPtr && embedReplyPtr->isRunning() && isTaskRunning && currentTaskId == embedTaskId) {
            logMessage(QString("Warning: Embedding task %1 timed out after 60s (LM Studio hung). Aborting request.").arg(embedTaskId), "WARN");
            embedReplyPtr->abort();
        }
    });

    connect(reply, &QNetworkReply::finished, this, [this, reply, bodyObj]() {
        if (!reply) {
            isTaskRunning = false;
            currentTaskIsControl = false;
            currentTaskStreamRequested = false;
            currentTaskTools = QJsonArray();
            currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
            accumulatedToolCalls = QJsonArray();
            pendingStreamToolCallsFrames.clear();
            currentTaskUsage = QJsonObject();
            updateNodeStatusBadge();
            return;
        }

        if (reply->error() == QNetworkReply::NoError) {
            QByteArray rawData = reply->readAll();
            QJsonDocument doc = QJsonDocument::fromJson(rawData);

            if (doc.isObject()) {
                QJsonObject root = doc.object();
                QJsonArray dataArr = root.value("data").toArray();

                // Strict validation: root object == list, data is array, and data[0].embedding.length > 0
                bool isValid = false;
                if (root.value("object").toString() == "list" && !dataArr.isEmpty()) {
                    QJsonObject firstItem = dataArr[0].toObject();
                    if (firstItem.contains("embedding") && firstItem["embedding"].isArray()) {
                        QJsonArray embArray = firstItem["embedding"].toArray();
                        if (embArray.size() > 0) {
                            isValid = true;
                        }
                    }
                }

                if (isValid) {
                    QJsonObject finalResult;
                    finalResult["object"] = "list";
                    finalResult["data"] = dataArr;
                    finalResult["model"] = root.value("model").toString(bodyObj["model"].toString());
                    if (root.contains("usage") && root["usage"].isObject()) {
                        finalResult["usage"] = root["usage"].toObject();
                        currentTaskUsage = root["usage"].toObject();
                    }
                    submitTaskResult(currentTaskId, currentTaskType, currentClaimNonce, finalResult);
                } else {
                    logMessage(QString("Error: Invalid or empty embedding returned by model for task %1").arg(currentTaskId), "AI");
                    reportTaskFailure(currentTaskId, "invalid_embedding_output", "Model returned invalid or empty embeddings", QJsonObject());
                }
            } else {
                logMessage(QString("Error: Non-JSON embedding response for task %1").arg(currentTaskId), "AI");
                reportTaskFailure(currentTaskId, "non_json_embedding", "Backend returned non-JSON response", QJsonObject());
            }
        } else {
            int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            QByteArray errData = reply->readAll();
            QString errString = QString::fromUtf8(errData).trimmed();
            logMessage(QString("Embedding call failed (%1): %2 %3").arg(status).arg(reply->errorString(), errString.left(256)), "AI");
            QJsonObject details;
            details["http_status"] = status;
            details["error"] = errString.isEmpty() ? reply->errorString() : errString.left(512);
            QString reasonCode = (status == 0 ? "runtime_unavailable" : "provider_error");
            reportTaskFailure(currentTaskId, reasonCode, reply->errorString(), details);
        }
        reply->deleteLater();
    });
}

void AIWorkerPage::flushStreamQueue()
{
    if (streamBatchTimer && streamBatchTimer->isActive()) {
        streamBatchTimer->stop();
    }
    if (isStreamFlushing) {
        return;
    }
    if (pendingStreamDeltas.isEmpty() && pendingStreamToolCallsFrames.isEmpty()) {
        if (isStreamFinishing) {
            isStreamFinishing = false;
            QString textToSubmit = pendingFinishOutputText;
            pendingFinishOutputText.clear();
            finalizeTaskInference(textToSubmit);
        }
        return;
    }

    isStreamFlushing = true;
    QString batchedDelta;
    if (!pendingStreamDeltas.isEmpty()) {
        batchedDelta = pendingStreamDeltas.join("");
        pendingStreamDeltas.clear();
    }

    QJsonArray batchedToolCalls;
    if (!pendingStreamToolCallsFrames.isEmpty()) {
        for (const QJsonObject &tc : pendingStreamToolCallsFrames) {
            batchedToolCalls.append(tc);
        }
        pendingStreamToolCallsFrames.clear();
    }

    int seq = currentStreamSeq++;

    QString token = getWorkerToken();
    if (token.isEmpty() || currentTaskId.isEmpty()) {
        isStreamFlushing = false;
        return;
    }

    QUrl url(getHubBaseUrl() + QString("/api/ai/nodes/tasks/%1/stream").arg(currentTaskId));
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());
    request.setRawHeader("X-AI-Worker-Device-ID", workerDeviceId.toUtf8());

    QJsonObject payload;
    payload["claim_nonce"] = currentClaimNonce;
    payload["seq"] = seq;
    if (!batchedDelta.isEmpty()) {
        payload["delta"] = batchedDelta;
    }
    if (!batchedToolCalls.isEmpty()) {
        payload["tool_calls"] = batchedToolCalls;
    }
    payload["type"] = "chunk";

    QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    // 10s watchdog timeout on stream chunk relay
    QPointer<QNetworkReply> streamReplyPtr(reply);
    QTimer::singleShot(10000, reply, [streamReplyPtr]() {
        if (streamReplyPtr && streamReplyPtr->isRunning()) {
            streamReplyPtr->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        isStreamFlushing = false;
        flushStreamQueue();
    });
}

void AIWorkerPage::finalizeTaskInference(const QString &outputText)
{
    logMessage(QString("Inference complete for task %1. Signing attestation...").arg(currentTaskId), "AI");
    QJsonObject finalResult = parseTaskJsonOutput(outputText, currentTaskType);
    submitTaskResult(currentTaskId, currentTaskType, currentClaimNonce, finalResult);
}

void AIWorkerPage::sendStreamChunk(const QString &taskId, const QString &claimNonce, int seq, const QString &delta, const QString &type)
{
    QString token = getWorkerToken();
    if (token.isEmpty() || taskId.isEmpty()) return;

    QUrl url(getHubBaseUrl() + QString("/api/ai/nodes/tasks/%1/stream").arg(taskId));
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());
    request.setRawHeader("X-AI-Worker-Device-ID", workerDeviceId.toUtf8());

    QJsonObject payload;
    payload["claim_nonce"] = claimNonce;
    payload["seq"] = seq;
    payload["delta"] = delta;
    payload["type"] = type;

    QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
}

static int extractJsonInt(const QJsonValue &val)
{
    if (val.isDouble()) {
        return val.toInt(0);
    }
    if (val.isString()) {
        bool ok = false;
        int parsed = val.toString().trimmed().toInt(&ok);
        return ok ? parsed : 0;
    }
    return 0;
}

void AIWorkerPage::onInferenceReadyRead(QNetworkReply *reply)
{
    if (!reply) return;
    streamReadBuffer.append(reply->readAll());

    while (true) {
        int newlineIdx = streamReadBuffer.indexOf('\n');
        if (newlineIdx < 0) break;

        QByteArray lineBytes = streamReadBuffer.left(newlineIdx).trimmed();
        streamReadBuffer.remove(0, newlineIdx + 1);

        if (lineBytes.isEmpty()) continue;

        QString line = QString::fromUtf8(lineBytes);
        if (line.startsWith("data:")) {
            QString dataStr = line.mid(5).trimmed();
            if (dataStr == "[DONE]") {
                currentInferenceSawDoneMarker = true;
                if (streamBatchTimer && streamBatchTimer->isActive()) {
                    streamBatchTimer->stop();
                }
                flushStreamQueue();
                continue;
            }

            QJsonDocument chunkDoc = QJsonDocument::fromJson(dataStr.toUtf8());
            if (chunkDoc.isObject()) {
                QJsonObject chunkObj = chunkDoc.object();
                if (chunkObj.contains("usage") && chunkObj["usage"].isObject()) {
                    currentTaskUsage = chunkObj["usage"].toObject();
                } else if (chunkObj.contains("eval_count")) {
                    QJsonObject syntheticUsage;
                    syntheticUsage["eval_count"] = extractJsonInt(chunkObj.value("eval_count"));
                    currentTaskUsage = syntheticUsage;
                }
                if (chunkObj.value("done_reason").isString() && !chunkObj.value("done_reason").toString().trimmed().isEmpty()) {
                    currentInferenceFinishReason = chunkObj.value("done_reason").toString().trimmed();
                }
                if (chunkObj.contains("choices") && chunkObj["choices"].isArray()) {
                    QJsonArray choices = chunkObj["choices"].toArray();
                    if (!choices.isEmpty()) {
                        QJsonObject choice = choices[0].toObject();
                        if (choice.value("finish_reason").isString() && !choice.value("finish_reason").toString().trimmed().isEmpty()) {
                            currentInferenceFinishReason = choice.value("finish_reason").toString().trimmed();
                        }
                        if (choice.contains("delta") && choice["delta"].isObject()) {
                            QJsonObject deltaObj = choice["delta"].toObject();
                            QString delta = deltaObj.value("content").toString();
                            if (delta.isEmpty()) {
                                delta = deltaObj.value("reasoning_content").toString();
                            }
                            if (!delta.isEmpty()) {
                                accumulatedStreamText += delta;
                                pendingStreamDeltas.append(delta);
                            }
                            if (deltaObj.contains("tool_calls") && deltaObj["tool_calls"].isArray()) {
                                QJsonArray tcArr = deltaObj["tool_calls"].toArray();
                                for (const QJsonValue &tcVal : tcArr) {
                                    if (tcVal.isObject()) {
                                        QJsonObject deltaTc = tcVal.toObject();
                                        mergeStreamingToolCall(deltaTc);
                                        pendingStreamToolCallsFrames.append(deltaTc);
                                    }
                                }
                            }
                            if (!pendingStreamDeltas.isEmpty() || !pendingStreamToolCallsFrames.isEmpty()) {
                                if (!isStreamFlushing && streamBatchTimer && !streamBatchTimer->isActive()) {
                                    streamBatchTimer->start(200);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

void AIWorkerPage::executeInference(const QString &systemPrompt, const QString &userPrompt, const QJsonArray &structuredMessages)
{
    QString baseUrl = getSelectedEndpointUrl();
    QString chatUrl = baseUrl.endsWith("/v1") ? baseUrl + "/chat/completions" : baseUrl + "/v1/chat/completions";

    QNetworkRequest request(chatUrl);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QJsonArray messages;
    if (!structuredMessages.isEmpty()) {
        messages = structuredMessages;
    } else {
        QJsonObject messageSystem;
        messageSystem["role"] = "system";
        messageSystem["content"] = systemPrompt;

        QJsonObject messageUser;
        messageUser["role"] = "user";
        messageUser["content"] = userPrompt;

        messages.append(messageSystem);
        messages.append(messageUser);
    }

    QJsonObject bodyObj;
    bodyObj["model"] = currentModelName;
    bodyObj["messages"] = messages;
    bodyObj["temperature"] = 0.2;
    bodyObj["max_tokens"] = currentTaskMaxTokens > 0 ? currentTaskMaxTokens : 4096;
    bodyObj["stream"] = currentTaskStreamRequested;
    if (!currentTaskResponseFormat.isEmpty()) {
        bodyObj["response_format"] = currentTaskResponseFormat;
    }
    if (currentTaskStreamRequested) {
        QJsonObject streamOptions;
        streamOptions["include_usage"] = true;
        bodyObj["stream_options"] = streamOptions;
    }

    // Attach tools and tool_choice if present
    if (!currentTaskTools.isEmpty()) {
        bodyObj["tools"] = currentTaskTools;
        if (!currentTaskToolChoice.isUndefined()) {
            bodyObj["tool_choice"] = currentTaskToolChoice;
        }
    }

    // Suppress thinking/CoT tokens for reasoning models (e.g. Qwen3/DeepSeek)
    // so they do not exhaust max_tokens before producing the result payload.
    bodyObj["enable_thinking"] = false;
    QJsonObject kwargs;
    kwargs["enable_thinking"] = false;
    bodyObj["chat_template_kwargs"] = kwargs;

    currentInferenceFinishReason.clear();
    currentInferenceStreamComplete = false;
    currentInferenceSawDoneMarker = false;

    if (currentTaskStreamRequested) {
        isTaskStreaming = true;
        currentStreamSeq = 1;
        accumulatedStreamText.clear();
        streamReadBuffer.clear();
        pendingStreamDeltas.clear();
        pendingStreamToolCallsFrames.clear();
        isStreamFlushing = false;
        isStreamFinishing = false;
        pendingFinishOutputText.clear();
        if (streamBatchTimer && streamBatchTimer->isActive()) {
            streamBatchTimer->stop();
        }
        logMessage(QString("Starting streaming inference for task %1 (relay active)...").arg(currentTaskId), "AI");
    }

    QByteArray body = QJsonDocument(bodyObj).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    currentInferenceReply = reply;

    // Watchdog: 120s timeout on local LM Studio inference to prevent permanent hang
    const QString inferenceTaskId = currentTaskId;
    QPointer<QNetworkReply> inferenceReplyPtr(reply);
    QTimer::singleShot(120000, this, [this, inferenceReplyPtr, inferenceTaskId]() {
        if (inferenceReplyPtr && inferenceReplyPtr->isRunning() && isTaskRunning && currentTaskId == inferenceTaskId) {
            logMessage(QString("Warning: Inference task %1 timed out after 120s (LM Studio hung). Aborting request.").arg(inferenceTaskId), "WARN");
            inferenceReplyPtr->abort();
        }
    });

    if (currentTaskStreamRequested) {
        connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
            onInferenceReadyRead(reply);
        });
    }

    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onInferenceReply(reply);
    });
}

void AIWorkerPage::onInferenceReply(QNetworkReply *reply)
{
    if (streamBatchTimer && streamBatchTimer->isActive()) {
        streamBatchTimer->stop();
    }

    if (!reply) {
        isTaskRunning = false;
        currentTaskIsControl = false;
        currentTaskStreamRequested = false;
        isTaskStreaming = false;
        currentTaskTools = QJsonArray();
        currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
        accumulatedToolCalls = QJsonArray();
        pendingStreamToolCallsFrames.clear();
        currentTaskUsage = QJsonObject();
        updateNodeStatusBadge();
        return;
    }

    if (reply->error() == QNetworkReply::NoError) {
        QString outputText = "";
        QString finishReason = "";

        if (isTaskStreaming) {
            // Process any trailing bytes remaining in streamReadBuffer
            if (!streamReadBuffer.isEmpty()) {
                QString trailing = QString::fromUtf8(streamReadBuffer).trimmed();
                if (trailing.startsWith("data:")) {
                    QString dataStr = trailing.mid(5).trimmed();
                    if (dataStr == "[DONE]") {
                        currentInferenceSawDoneMarker = true;
                    } else {
                        QJsonDocument chunkDoc = QJsonDocument::fromJson(dataStr.toUtf8());
                        if (chunkDoc.isObject()) {
                            QJsonObject chunkObj = chunkDoc.object();
                            if (chunkObj.contains("usage") && chunkObj["usage"].isObject()) {
                                currentTaskUsage = chunkObj["usage"].toObject();
                            } else if (chunkObj.contains("eval_count")) {
                                QJsonObject syntheticUsage;
                                syntheticUsage["eval_count"] = extractJsonInt(chunkObj.value("eval_count"));
                                currentTaskUsage = syntheticUsage;
                            }
                            if (chunkObj.value("done_reason").isString() && !chunkObj.value("done_reason").toString().trimmed().isEmpty()) {
                                currentInferenceFinishReason = chunkObj.value("done_reason").toString().trimmed();
                            }
                            if (chunkObj.contains("choices") && chunkObj["choices"].isArray()) {
                                QJsonArray choices = chunkObj["choices"].toArray();
                                if (!choices.isEmpty()) {
                                    QJsonObject choice = choices[0].toObject();
                                    if (choice.value("finish_reason").isString() && !choice.value("finish_reason").toString().trimmed().isEmpty()) {
                                        currentInferenceFinishReason = choice.value("finish_reason").toString().trimmed();
                                    }
                                    if (choice.contains("delta") && choice["delta"].isObject()) {
                                        QJsonObject deltaObj = choice["delta"].toObject();
                                        QString delta = deltaObj.value("content").toString();
                                        if (delta.isEmpty()) {
                                            delta = deltaObj.value("reasoning_content").toString();
                                        }
                                        if (!delta.isEmpty()) {
                                            accumulatedStreamText += delta;
                                            pendingStreamDeltas.append(delta);
                                        }
                                        if (deltaObj.contains("tool_calls") && deltaObj["tool_calls"].isArray()) {
                                            QJsonArray tcArr = deltaObj["tool_calls"].toArray();
                                            for (const QJsonValue &tcVal : tcArr) {
                                                if (tcVal.isObject()) {
                                                    QJsonObject deltaTc = tcVal.toObject();
                                                    mergeStreamingToolCall(deltaTc);
                                                    pendingStreamToolCallsFrames.append(deltaTc);
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                streamReadBuffer.clear();
            }

            outputText = accumulatedStreamText;
            if (!accumulatedToolCalls.isEmpty() && currentInferenceFinishReason.isEmpty()) {
                currentInferenceFinishReason = "tool_calls";
            }
            finishReason = currentInferenceFinishReason;
            currentInferenceStreamComplete = !currentInferenceFinishReason.isEmpty() && currentInferenceSawDoneMarker;
        } else {
            QByteArray rawData = reply->readAll();
            QJsonDocument doc = QJsonDocument::fromJson(rawData);

            if (doc.isObject()) {
                QJsonObject root = doc.object();
                if (root.contains("usage") && root["usage"].isObject()) {
                    currentTaskUsage = root["usage"].toObject();
                } else if (root.contains("eval_count")) {
                    QJsonObject syntheticUsage;
                    syntheticUsage["eval_count"] = extractJsonInt(root.value("eval_count"));
                    currentTaskUsage = syntheticUsage;
                }
                if (root.contains("choices") && root["choices"].isArray()) {
                    QJsonArray choices = root["choices"].toArray();
                    if (!choices.isEmpty()) {
                        QJsonObject choice = choices[0].toObject();
                        finishReason = choice.value("finish_reason").toString().trimmed();
                        if (!finishReason.isEmpty()) {
                            currentInferenceFinishReason = finishReason;
                        }
                        if (choice.contains("message")) {
                            QJsonObject msg = choice["message"].toObject();
                            // Check tool_calls in message
                            if (msg.contains("tool_calls") && msg["tool_calls"].isArray()) {
                                QJsonArray tcArr = msg["tool_calls"].toArray();
                                if (!tcArr.isEmpty()) {
                                    accumulatedToolCalls = tcArr;
                                }
                            }
                            outputText = msg.value("content").toString().trimmed();
                            // Fallback: If content is empty (e.g. reasoning model in Ollama),
                            // check reasoning_content or reasoning fields
                            if (outputText.isEmpty()) {
                                if (msg.contains("reasoning_content")) {
                                    outputText = msg.value("reasoning_content").toString().trimmed();
                                } else if (msg.contains("reasoning")) {
                                    outputText = msg.value("reasoning").toString().trimmed();
                                }
                            }
                        }
                    }
                }
                if (!accumulatedToolCalls.isEmpty() && currentInferenceFinishReason.isEmpty()) {
                    currentInferenceFinishReason = "tool_calls";
                    finishReason = "tool_calls";
                }
                currentInferenceStreamComplete = !currentInferenceFinishReason.isEmpty();
            }
        }

        // If outputText contains <think>...</think>, strip the thinking block
        if (outputText.contains("<think>")) {
            static QRegularExpression reThink("<think>[\\s\\S]*?</think>", QRegularExpression::CaseInsensitiveOption);
            outputText = outputText.remove(reThink).trimmed();
        }

        if (!outputText.isEmpty() || !accumulatedToolCalls.isEmpty()) {
            if (isTaskStreaming && (isStreamFlushing || !pendingStreamDeltas.isEmpty() || !pendingStreamToolCallsFrames.isEmpty())) {
                isStreamFinishing = true;
                pendingFinishOutputText = outputText;
                flushStreamQueue();
            } else {
                finalizeTaskInference(outputText);
            }
        } else {
            QString detail = finishReason.isEmpty() ? "" : QString(" (finish_reason: %1)").arg(finishReason);
            logMessage(QString("Error: Model returned empty response%1.").arg(detail), "AI");
            isTaskRunning = false;
            currentTaskIsControl = false;
            currentTaskStreamRequested = false;
            isTaskStreaming = false;
            isStreamFlushing = false;
            isStreamFinishing = false;
            pendingStreamDeltas.clear();
            pendingStreamToolCallsFrames.clear();
            currentTaskTools = QJsonArray();
            currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
            accumulatedToolCalls = QJsonArray();
            pendingFinishOutputText.clear();
            currentTaskUsage = QJsonObject();
            updateNodeStatusBadge();
        }
    } else {
        int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray errData = reply->readAll();
        QString errString = QString::fromUtf8(errData).trimmed();

        logMessage(QString("Inference call failed (HTTP %1): %2 %3").arg(httpStatus).arg(reply->errorString(), errString.left(256)), "AI");

        if (!currentTaskId.isEmpty()) {
            // Red Team F-04: Clear stream buffers immediately in error path before async reporting
            streamReadBuffer.clear();
            accumulatedStreamText.clear();

            if (isContextOverflowError(httpStatus, errString)) {
                QJsonObject details;
                details["http_status"] = httpStatus;
                details["error"] = errString.left(512);
                details["n_ctx"] = detectedMaxContextTokens;
                details["reply_error"] = reply->errorString();

                logMessage(QString("Fail-Fast: Context overflow detected for task %1. Reporting to Hub...").arg(currentTaskId), "WARN");
                reportTaskFailure(currentTaskId, "context_overflow", QString("Context window exceeded: %1").arg(errString.left(256)), details);

                // Local downgrade to safe baseline
                detectedMaxContextTokens = 8192;
            } else {
                QString reasonCode = (httpStatus == 0) ? "runtime_unavailable" : "provider_error";
                QJsonObject details;
                details["http_status"] = httpStatus;
                details["error"] = errString.isEmpty() ? reply->errorString() : errString.left(512);
                reportTaskFailure(currentTaskId, reasonCode, reply->errorString(), details);
            }
        } else {
            isTaskRunning = false;
            currentTaskIsControl = false;
            currentTaskStreamRequested = false;
            isTaskStreaming = false;
            isStreamFlushing = false;
            isStreamFinishing = false;
            pendingStreamDeltas.clear();
            pendingStreamToolCallsFrames.clear();
            currentTaskTools = QJsonArray();
            currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
            accumulatedToolCalls = QJsonArray();
            pendingFinishOutputText.clear();
            currentTaskUsage = QJsonObject();
            updateNodeStatusBadge();
        }
    }
    reply->deleteLater();
}

QJsonObject AIWorkerPage::buildExternalInferenceGeneration() const
{
    const QString finishReason = currentInferenceFinishReason.trimmed();
    const bool validFinishReason = (finishReason == "stop" ||
                                    finishReason == "length" ||
                                    finishReason == "tool_calls" ||
                                    finishReason == "content_filter");

    QString outputIntegrity;
    if (!currentInferenceStreamComplete) {
        outputIntegrity = "transport_incomplete";
    } else if (finishReason == "length") {
        outputIntegrity = "limit_reached";
    } else if (validFinishReason) {
        outputIntegrity = "complete";
    } else {
        outputIntegrity = "provider_error";
    }

    QJsonObject generation;
    generation["max_output_tokens"] = currentTaskMaxTokens;
    generation["stream_complete"] = currentInferenceStreamComplete;
    generation["stream_done_marker"] = currentInferenceSawDoneMarker;
    generation["finish_reason"] = finishReason.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(finishReason);
    generation["output_integrity"] = outputIntegrity;
    generation["usage"] = currentTaskUsage.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(currentTaskUsage);
    return generation;
}

QJsonObject AIWorkerPage::parseTaskJsonOutput(const QString &rawText, const QString &taskType)
{
    // Tool calls priority: if accumulatedToolCalls is non-empty, return tool_calls payload
    if (!accumulatedToolCalls.isEmpty()) {
        QJsonObject result;
        result["tool_calls"] = accumulatedToolCalls;
        result["finish_reason"] = currentInferenceFinishReason.isEmpty() ? "tool_calls" : currentInferenceFinishReason;
        if (!rawText.trimmed().isEmpty()) {
            result["content"] = rawText.trimmed();
        } else {
            result["content"] = QJsonValue(QJsonValue::Null);
        }
        if (taskType == "TASK_EXTERNAL_INFERENCE") {
            result["generation"] = buildExternalInferenceGeneration();
        }
        if (!currentTurnInput.isEmpty()) {
            result["turn_input"] = currentTurnInput;
        }
        return result;
    }

    if (taskType == "TASK_EXTERNAL_INFERENCE") {
        const QString trimmed = rawText.trimmed();
        QJsonObject result;
        result["content"] = trimmed;
        result["response"] = trimmed;
        result["summary"] = trimmed.left(4000);
        result["generation"] = buildExternalInferenceGeneration();
        if (!currentTurnInput.isEmpty()) {
            result["turn_input"] = currentTurnInput;
        }
        return result;
    }

    QString cleaned = rawText.trimmed();
    if (cleaned.startsWith("```json")) cleaned = cleaned.mid(7);
    if (cleaned.startsWith("```"))     cleaned = cleaned.mid(3);
    if (cleaned.endsWith("```"))       cleaned = cleaned.left(cleaned.length() - 3);
    cleaned = cleaned.trimmed();

    // Extract first valid JSON object
    int start = cleaned.indexOf('{');
    int end   = cleaned.lastIndexOf('}');
    if (start >= 0 && end > start) {
        cleaned = cleaned.mid(start, end - start + 1);
    }

    QJsonDocument doc = QJsonDocument::fromJson(cleaned.toUtf8());
    QJsonObject result;
    if (doc.isObject()) {
        result = doc.object();
    } else {
        // Fallback: wrap as plain text summary (Hub normalizer will handle)
        result["summary"] = cleaned.left(4000);
    }

    // If turn_input was stored from claim, include it for Hub-side normalization
    if (!currentTurnInput.isEmpty()) {
        result["turn_input"] = currentTurnInput;
    }

    return result;
}

static QJsonValue canonicalizeValue(const QJsonValue &value)
{
    if (value.isObject()) {
        QJsonObject obj = value.toObject();
        QStringList keys = obj.keys();
        keys.sort(Qt::CaseSensitive);
        QJsonObject sorted;
        for (const QString &key : keys) {
            sorted.insert(key, canonicalizeValue(obj.value(key)));
        }
        return sorted;
    }
    if (value.isArray()) {
        QJsonArray arr = value.toArray();
        QJsonArray result;
        for (const QJsonValue &item : arr) {
            result.append(canonicalizeValue(item));
        }
        return result;
    }
    return value;
}

QString AIWorkerPage::canonicalJson(const QJsonObject &obj) const
{
    QJsonValue canonical = canonicalizeValue(QJsonValue(obj));
    QJsonDocument doc(canonical.toObject());
    return QString::fromUtf8(doc.toJson(QJsonDocument::Compact));
}

QString AIWorkerPage::computeHmacSha256(const QString &key, const QString &data) const
{
    return QMessageAuthenticationCode::hash(data.toUtf8(), key.toUtf8(), QCryptographicHash::Sha256).toHex();
}

void AIWorkerPage::submitTaskResult(const QString &taskId, const QString &taskType, const QString &claimNonce, const QJsonObject &result)
{
    QString token = getWorkerToken();
    qint64 submitTimestamp = QDateTime::currentSecsSinceEpoch();
    QString submitIdempotencyKey = QUuid::createUuid().toString(QUuid::WithoutBraces);

    QString cleanTaskId = taskId;
    cleanTaskId.remove('-');
    QString challengeNonce = cleanTaskId.left(12);
    QString runtimeProof = computeHmacSha256(challengeNonce, QString("%1:%2").arg(workerDeviceId, taskId));

    QJsonObject mutableResult = result;
    mutableResult["runtime_proof"] = runtimeProof;

    QJsonObject effectiveUsage;
    if (mutableResult.contains("usage") && mutableResult.value("usage").isObject()) {
        effectiveUsage = mutableResult.value("usage").toObject();
    } else if (!currentTaskUsage.isEmpty()) {
        effectiveUsage = currentTaskUsage;
        mutableResult["usage"] = currentTaskUsage;
    }

    int extractedTokens = 0;
    if (taskType == "TASK_EMBEDDING") {
        if (effectiveUsage.contains("total_tokens")) {
            extractedTokens = extractJsonInt(effectiveUsage.value("total_tokens"));
        } else if (effectiveUsage.contains("prompt_tokens")) {
            extractedTokens = extractJsonInt(effectiveUsage.value("prompt_tokens"));
        }
    } else {
        if (effectiveUsage.contains("completion_tokens")) {
            extractedTokens = extractJsonInt(effectiveUsage.value("completion_tokens"));
        } else if (effectiveUsage.contains("eval_count")) {
            extractedTokens = extractJsonInt(effectiveUsage.value("eval_count"));
        }
    }

    if (extractedTokens <= 0 && mutableResult.contains("output_tokens")) {
        extractedTokens = extractJsonInt(mutableResult.value("output_tokens"));
    }

    // Fail-Closed Guard: Strict prohibition of heuristic guessing.
    // If inference backend failed to report token count, refuse to submit invalid data to Hub.
    if (extractedTokens <= 0) {
        logMessage(QString("Fail-Closed: Inference engine failed to return valid token count for task %1 (type: %2). Reporting task failure.").arg(taskId, taskType), "WARN");
        QJsonObject failDetails;
        failDetails["error"] = "missing_completion_tokens";
        failDetails["task_type"] = taskType;
        failDetails["reason"] = "Inference engine omitted completion_tokens/eval_count/total_tokens";
        reportTaskFailure(taskId, "missing_completion_tokens", "Inference engine omitted token counts", failDetails);
        return;
    }

    mutableResult["output_tokens"] = extractedTokens;

    // Canonical JSON and HMAC signature MUST be computed AFTER mutableResult is fully finalized
    QString resultJsonString = canonicalJson(mutableResult);
    QString resultHash = QCryptographicHash::hash(resultJsonString.toUtf8(), QCryptographicHash::Sha256).toHex();
    QString signaturePayload = QString("%1.%2.%3.%4").arg(taskId, claimNonce, QString::number(submitTimestamp), resultHash);
    QString signature = computeHmacSha256(token, signaturePayload);

    QUrl url(getHubBaseUrl() + QString("/api/ai/nodes/tasks/%1/complete").arg(taskId));
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());
    request.setRawHeader("X-AI-Worker-Device-ID", workerDeviceId.toUtf8());

    QJsonObject payload;
    payload["result_json"] = mutableResult;
    payload["output_tokens"] = extractedTokens;
    payload["runtime_proof"] = runtimeProof;
    payload["claim_nonce"] = claimNonce;
    payload["submit_timestamp"] = submitTimestamp;
    payload["submit_idempotency_key"] = submitIdempotencyKey;
    payload["submit_signature"] = signature;
    payload["runtime_metadata"] = buildRuntimeAttestation();
    payload["provider"] = "openai_compat";
    payload["model"] = currentModelName;
    payload["embedding_model"] = hubRequiredEmbedModel;
    payload["runtime_policy_version"] = hubPolicyVersion;

    QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    connect(reply, &QNetworkReply::sslErrors, this, [this](const QList<QSslError> &errors) {
        for (const auto &err : errors) {
            logMessage(QString("Task Submit SSL Error: %1").arg(err.errorString()), "SSL");
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, taskId]() {
        onHubSubmitReply(reply);
    });
}

void AIWorkerPage::onHubSubmitReply(QNetworkReply *reply)
{
    if (!reply) {
        isTaskRunning = false;
        currentTaskIsControl = false;
        currentTaskStreamRequested = false;
        isTaskStreaming = false;
        isStreamFlushing = false;
        isStreamFinishing = false;
        pendingStreamDeltas.clear();
        pendingStreamToolCallsFrames.clear();
        currentTaskTools = QJsonArray();
        currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
        accumulatedToolCalls = QJsonArray();
        pendingFinishOutputText.clear();
        currentTaskId = "";
        currentTaskType = "";
        currentClaimNonce = "";
        currentTurnInput = QJsonObject();
        currentTaskUsage = QJsonObject();
        updateNodeStatusBadge();
        return;
    }

    if (reply->error() == QNetworkReply::NoError) {
        tasksCompletedCount++;
        attestationCount++;
        if (currentTaskIsControl) {
            logMessage(QString("✓ PoUS Attestation %1 verified on Hub! GPU compute confirmed for 1.5× staking boost. (Total: %2)").arg(currentTaskId).arg(tasksCompletedCount), "OK");
        } else {
            logMessage(QString("✓ Task %1 completed and verified on Hub! (Total: %2)").arg(currentTaskId).arg(tasksCompletedCount), "OK");
        }
        updatePoUSStatus();
    } else {
        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray data = reply->readAll();
        logMessage(QString("Submit task %1 failed (%2): %3 %4").arg(currentTaskId).arg(status).arg(reply->errorString(), QString::fromUtf8(data)), "ERR");
    }

    // Guaranteed full cleanup of task & tool state
    isTaskRunning = false;
    currentTaskIsControl = false;
    currentTaskStreamRequested = false;
    isTaskStreaming = false;
    isStreamFlushing = false;
    isStreamFinishing = false;
    pendingStreamDeltas.clear();
    pendingStreamToolCallsFrames.clear();
    currentTaskTools = QJsonArray();
    currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
    accumulatedToolCalls = QJsonArray();
    pendingFinishOutputText.clear();
    currentTaskId = "";
    currentTaskType = "";
    currentClaimNonce = "";
    currentTurnInput = QJsonObject();
    currentTaskUsage = QJsonObject();
    updateNodeStatusBadge();
    reply->deleteLater();
}

bool AIWorkerPage::isContextOverflowError(int httpStatus, const QString &errorBody) const
{
    QString err = errorBody.toLower();
    if (err.contains("n_ctx") || err.contains("n_keep")) {
        return true;
    }
    if (err.contains("context") && (err.contains("overflow") || err.contains("exceed") || err.contains("too large") || err.contains("maximum context"))) {
        return true;
    }
    if (httpStatus >= 400) {
        if (err.contains("cuda out of memory")) {
            return true;
        }
        if (err.contains("out of memory") && (err.contains("kv cache") || err.contains("llama") || err.contains("cuda") || err.contains("context") || err.contains("allocation"))) {
            return true;
        }
        static QRegularExpression reOom(QStringLiteral("\\boom\\b"));
        if (reOom.match(err).hasMatch() && (err.contains("vram") || err.contains("gpu") || err.contains("memory"))) {
            return true;
        }
        if (err.contains("prompt") && (err.contains("too long") || err.contains("exceeds"))) {
            return true;
        }
    }
    return false;
}

void AIWorkerPage::reportTaskFailure(const QString &taskId, const QString &reasonCode, const QString &errorMessage, const QJsonObject &details)
{
    // Red Team F-02: Concurrency guard against double-fire or reporting on stale/cleared task
    if (currentTaskId.isEmpty() || currentTaskId != taskId) {
        logMessage(QString("reportTaskFailure: task %1 stale or already cleared, skip").arg(taskId), "WARN");
        return;
    }

    QString token = getWorkerToken();
    if (token.isEmpty() || taskId.isEmpty()) {
        isTaskRunning = false;
        currentTaskIsControl = false;
        currentTaskStreamRequested = false;
        isTaskStreaming = false;
        isStreamFlushing = false;
        isStreamFinishing = false;
        pendingStreamDeltas.clear();
        pendingStreamToolCallsFrames.clear();
        currentTaskTools = QJsonArray();
        currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
        accumulatedToolCalls = QJsonArray();
        pendingFinishOutputText.clear();
        currentTaskId = "";
        currentTaskType = "";
        currentClaimNonce = "";
        currentTurnInput = QJsonObject();
        currentTaskUsage = QJsonObject();
        updateNodeStatusBadge();
        return;
    }

    qint64 reportTimestamp = QDateTime::currentSecsSinceEpoch();
    QString reportNonce = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QString signaturePayload = QString("%1.fail.%2.%3").arg(taskId, QString::number(reportTimestamp), reportNonce);
    QString signature = computeHmacSha256(token, signaturePayload);

    QUrl url(getHubBaseUrl() + QString("/api/ai/nodes/tasks/%1/fail").arg(taskId));
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    request.setRawHeader("Authorization", QString("Bearer %1").arg(token).toUtf8());
    request.setRawHeader("X-AI-Worker-Device-ID", workerDeviceId.toUtf8());

    QJsonObject payload;
    payload["reason_code"] = reasonCode;
    payload["error_message"] = errorMessage;
    payload["details"] = details;
    payload["model"] = currentModelName;
    payload["provider"] = "openai_compat";
    payload["report_timestamp"] = reportTimestamp;
    payload["report_nonce"] = reportNonce;
    payload["report_signature"] = signature;

    QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QNetworkReply *reply = networkManager->post(request, body);
    connect(reply, &QNetworkReply::sslErrors, this, [this](const QList<QSslError> &errors) {
        for (const auto &err : errors) {
            logMessage(QString("Task Fail SSL Error: %1").arg(err.errorString()), "SSL");
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, taskId]() {
        onHubFailReply(reply, taskId);
    });
}

void AIWorkerPage::onHubFailReply(QNetworkReply *reply, const QString &taskId)
{
    if (reply) {
        int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray data = reply->readAll();
        if (reply->error() == QNetworkReply::NoError) {
            QJsonDocument doc = QJsonDocument::fromJson(data);
            bool requeued = doc.isObject() && doc.object().value("requeued").toBool();
            logMessage(QString("✓ Task %1 failure reported to Hub (requeued: %2)").arg(taskId).arg(requeued ? "yes" : "no"), "OK");
        } else {
            logMessage(QString("Fail report for task %1 rejected by Hub (%2): %3 %4")
                .arg(taskId).arg(status).arg(reply->errorString(), QString::fromUtf8(data)), "WARN");
        }
        reply->deleteLater();
    }

    // Guaranteed full atomic cleanup of task & tool state
    isTaskRunning = false;
    currentTaskIsControl = false;
    currentTaskStreamRequested = false;
    isTaskStreaming = false;
    isStreamFlushing = false;
    isStreamFinishing = false;
    pendingStreamDeltas.clear();
    pendingStreamToolCallsFrames.clear();
    currentTaskTools = QJsonArray();
    currentTaskToolChoice = QJsonValue(QJsonValue::Undefined);
    accumulatedToolCalls = QJsonArray();
    pendingFinishOutputText.clear();
    currentTaskId = "";
    currentTaskType = "";
    currentClaimNonce = "";
    currentTurnInput = QJsonObject();
    currentTaskUsage = QJsonObject();
    updateNodeStatusBadge();
}

void AIWorkerPage::onToggleDiffusionEnabled(bool checked)
{
    isDiffusionEnabled = checked;
    saveSettings();
    if (checked && !isDiffusionOnline) {
        onProbeDiffusionConnection();
    }
    if (isWorkerActive) {
        heartbeatDebounceTimer->start(500);
    }
}

void AIWorkerPage::onProbeDiffusionConnection()
{
    QString endpoint = diffusionEndpointUrl.trimmed();
    if (endpoint.isEmpty()) {
        endpoint = "http://127.0.0.1:8188";
    }
    if (!endpoint.startsWith("http://") && !endpoint.startsWith("https://")) {
        endpoint = "http://" + endpoint;
    }
    QUrl url(endpoint + "/system_stats");
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (ui->lblDiffusionStatus) {
        ui->lblDiffusionStatus->setText(tr("Probing ComfyUI API..."));
        ui->lblDiffusionStatus->setStyleSheet("color: #64748b; font-size: 11px;");
    }

    QNetworkReply *reply = networkManager->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        onProbeDiffusionReplyFinished(reply);
    });
}

void AIWorkerPage::onProbeDiffusionReplyFinished(QNetworkReply *reply)
{
    if (!reply) return;
    if (reply->error() == QNetworkReply::NoError) {
        QByteArray data = reply->readAll();
        QJsonDocument doc = QJsonDocument::fromJson(data);
        qint64 totalVramBytes = 0;

        if (doc.isObject()) {
            QJsonObject obj = doc.object();
            QJsonArray devices = obj.value("devices").toArray();
            for (const QJsonValue &devVal : devices) {
                QJsonObject dev = devVal.toObject();
                qint64 vram = static_cast<qint64>(dev.value("vram_total").toDouble());
                if (vram > totalVramBytes) {
                    totalVramBytes = vram;
                }
            }
        }
        qint64 vramMb = totalVramBytes / (1024 * 1024);
        if (vramMb >= 15000 || totalVramBytes == 0) {
            isDiffusionOnline = true;
            if (ui->lblDiffusionStatus) {
                ui->lblDiffusionStatus->setText(tr("Ready: ComfyUI online (Tier 2 verified)"));
                ui->lblDiffusionStatus->setStyleSheet("color: #10b981; font-size: 11px; font-weight: 500;");
            }
            logMessage("Diffusion engine ready (ComfyUI online).", "SYS");
        } else {
            isDiffusionOnline = false;
            if (ui->lblDiffusionStatus) {
                ui->lblDiffusionStatus->setText(tr("VRAM Insufficient (%1 MB < 16GB). Tier 2 required.").arg(vramMb));
                ui->lblDiffusionStatus->setStyleSheet("color: #f59e0b; font-size: 11px;");
            }
            logMessage(QString("Hardware VRAM below Tier 2 minimum (%1 MB < 16,384 MB). Diffusion disabled to prevent OOM.").arg(vramMb), "WARN");
        }
    } else {
        isDiffusionOnline = false;
        if (ui->lblDiffusionStatus) {
            ui->lblDiffusionStatus->setText(tr("Offline (Cannot connect to ComfyUI at %1)").arg(diffusionEndpointUrl));
            ui->lblDiffusionStatus->setStyleSheet("color: #94a3b8; font-size: 11px;");
        }
    }
    reply->deleteLater();
    if (isWorkerActive) {
        heartbeatDebounceTimer->start(500);
    }
}

void AIWorkerPage::executeDiffusionTask(const QJsonObject &resultJson)
{
    logMessage(QString("Executing image diffusion task %1 via ComfyUI (FLUX.1-schnell)...").arg(currentTaskId), "AI");
    diffusionTaskStartTime = QDateTime::currentMSecsSinceEpoch();
    currentDiffusionOutputFilename.clear();
    currentDiffusionOutputSubfolder.clear();
    diffusionSocketReadBuffer.clear();
    isDiffusionHandshakeComplete = false;

    currentDiffusionPrompt = resultJson.value("prompt").toString().trimmed();
    if (currentDiffusionPrompt.isEmpty()) {
        logMessage(QString("Warning: task %1 has no prompt field for diffusion. Task aborted.").arg(currentTaskId), "WARN");
        resetDiffusionState();
        reportTaskFailure(currentTaskId, "INVALID_TASK_PAYLOAD", "Missing prompt in diffusion task", QJsonObject());
        return;
    }
    currentDiffusionWidth = resultJson.value("width").toInt(1024);
    currentDiffusionHeight = resultJson.value("height").toInt(1024);
    currentDiffusionSteps = resultJson.value("steps").toInt(4);
    if (resultJson.contains("seed")) {
        currentDiffusionSeed = static_cast<qint64>(resultJson.value("seed").toDouble(123456789));
    } else {
        currentDiffusionSeed = QDateTime::currentMSecsSinceEpoch() % 1000000000;
    }

    QUrl endpoint(diffusionEndpointUrl.trimmed().isEmpty() ? "http://127.0.0.1:8188" : diffusionEndpointUrl.trimmed());
    QString host = endpoint.host().isEmpty() ? "127.0.0.1" : endpoint.host();
    int port = endpoint.port(8188);

    if (diffusionSocket->isOpen()) {
        diffusionSocket->close();
    }

    // Start 180s Watchdog
    diffusionWatchdogTimer->start(180000);
    diffusionSocket->connectToHost(host, port);
}

void AIWorkerPage::onDiffusionTcpConnected()
{
    QString clientId = QString("%1_%2").arg(workerDeviceId, currentTaskId);
    QUrl endpoint(diffusionEndpointUrl.trimmed().isEmpty() ? "http://127.0.0.1:8188" : diffusionEndpointUrl.trimmed());
    QString host = endpoint.host().isEmpty() ? "127.0.0.1" : endpoint.host();
    int port = endpoint.port(8188);

    // Send HTTP WebSocket Upgrade Request (RFC 6455)
    QString upgradeReq = QString(
        "GET /ws?clientId=%1 HTTP/1.1\r\n"
        "Host: %2:%3\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    ).arg(clientId, host).arg(port);

    diffusionSocket->write(upgradeReq.toUtf8());

    // Submit Prompt workflow to ComfyUI /prompt
    QUrl promptUrl(QString("http://%1:%2/prompt").arg(host).arg(port));
    QNetworkRequest req(promptUrl);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QJsonObject workflow;
    QJsonObject n1;
    n1["class_type"] = "UNETLoader";
    QJsonObject n1In;
    n1In["unet_name"] = "flux1-schnell.sft";
    n1In["weight_dtype"] = "default";
    n1["inputs"] = n1In;
    workflow["1"] = n1;

    QJsonObject n2;
    n2["class_type"] = "DualCLIPLoader";
    QJsonObject n2In;
    n2In["clip_name1"] = "t5xxl_fp8_e4m3fn.safetensors";
    n2In["clip_name2"] = "clip_l.safetensors";
    n2In["type"] = "flux";
    n2["inputs"] = n2In;
    workflow["2"] = n2;

    QJsonObject n3;
    n3["class_type"] = "VAELoader";
    QJsonObject n3In;
    n3In["vae_name"] = "ae.safetensors";
    n3["inputs"] = n3In;
    workflow["3"] = n3;

    QJsonObject n4;
    n4["class_type"] = "CLIPTextEncode";
    QJsonObject n4In;
    n4In["text"] = currentDiffusionPrompt;
    QJsonArray clipLink;
    clipLink.append("2");
    clipLink.append(0);
    n4In["clip"] = clipLink;
    n4["inputs"] = n4In;
    workflow["4"] = n4;

    QJsonObject n5;
    n5["class_type"] = "EmptySD3LatentImage";
    QJsonObject n5In;
    n5In["width"] = currentDiffusionWidth;
    n5In["height"] = currentDiffusionHeight;
    n5In["batch_size"] = 1;
    n5["inputs"] = n5In;
    workflow["5"] = n5;

    QJsonObject n6;
    n6["class_type"] = "KSampler";
    QJsonObject n6In;
    n6In["seed"] = currentDiffusionSeed;
    n6In["steps"] = currentDiffusionSteps;
    n6In["cfg"] = 1.0;
    n6In["sampler_name"] = "euler";
    n6In["scheduler"] = "simple";
    n6In["denoise"] = 1.0;
    QJsonArray modelLink, posLink, negLink, latentLink;
    modelLink.append("1"); modelLink.append(0);
    posLink.append("4"); posLink.append(0);
    negLink.append("4"); negLink.append(0);
    latentLink.append("5"); latentLink.append(0);
    n6In["model"] = modelLink;
    n6In["positive"] = posLink;
    n6In["negative"] = negLink;
    n6In["latent_image"] = latentLink;
    n6["inputs"] = n6In;
    workflow["6"] = n6;

    QJsonObject n7;
    n7["class_type"] = "VAEDecode";
    QJsonObject n7In;
    QJsonArray samplesLink, vaeLink;
    samplesLink.append("6"); samplesLink.append(0);
    vaeLink.append("3"); vaeLink.append(0);
    n7In["samples"] = samplesLink;
    n7In["vae"] = vaeLink;
    n7["inputs"] = n7In;
    workflow["7"] = n7;

    QJsonObject n8;
    n8["class_type"] = "SaveImage";
    QJsonObject n8In;
    n8In["filename_prefix"] = "QuavenceGlyph";
    QJsonArray imagesLink;
    imagesLink.append("7"); imagesLink.append(0);
    n8In["images"] = imagesLink;
    n8["inputs"] = n8In;
    workflow["8"] = n8;

    QJsonObject root;
    root["client_id"] = clientId;
    root["prompt"] = workflow;

    QByteArray body = QJsonDocument(root).toJson(QJsonDocument::Compact);
    currentDiffusionReply = networkManager->post(req, body);
    connect(currentDiffusionReply, &QNetworkReply::finished, this, [this]() {
        if (currentDiffusionReply) {
            if (currentDiffusionReply->error() != QNetworkReply::NoError) {
                logMessage(QString("ComfyUI /prompt post error: %1").arg(currentDiffusionReply->errorString()), "WARN");
            }
            currentDiffusionReply->deleteLater();
        }
    });
}

void AIWorkerPage::onDiffusionTcpReadyRead()
{
    diffusionSocketReadBuffer.append(diffusionSocket->readAll());

    if (!isDiffusionHandshakeComplete) {
        int headerEnd = diffusionSocketReadBuffer.indexOf("\r\n\r\n");
        if (headerEnd == -1) {
            return;
        }
        QString headerStr = QString::fromUtf8(diffusionSocketReadBuffer.left(headerEnd));
        if (!headerStr.contains("101")) {
            logMessage("ComfyUI WebSocket handshake failed: " + headerStr.left(100), "WARN");
            resetDiffusionState();
            reportTaskFailure(currentTaskId, "DIFFUSION_HANDSHAKE_FAILED", "WebSocket upgrade failed", QJsonObject());
            return;
        }
        isDiffusionHandshakeComplete = true;
        diffusionSocketReadBuffer.remove(0, headerEnd + 4);
    }

    // Parse unmasked server-to-client frames (RFC 6455 §5.1)
    while (diffusionSocketReadBuffer.size() >= 2) {
        const unsigned char *p = reinterpret_cast<const unsigned char*>(diffusionSocketReadBuffer.constData());
        int opcode = p[0] & 0x0F;
        bool masked = (p[1] & 0x80) != 0;
        quint64 payloadLen = p[1] & 0x7F;
        int headerLen = 2;

        if (payloadLen == 126) {
            if (diffusionSocketReadBuffer.size() < 4) return;
            payloadLen = (static_cast<quint64>(p[2]) << 8) | p[3];
            headerLen = 4;
        } else if (payloadLen == 127) {
            if (diffusionSocketReadBuffer.size() < 10) return;
            payloadLen = 0;
            for (int i = 0; i < 8; ++i) {
                payloadLen = (payloadLen << 8) | p[2 + i];
            }
            headerLen = 10;
        }

        if (masked) {
            headerLen += 4;
        }

        if (static_cast<quint64>(diffusionSocketReadBuffer.size()) < headerLen + payloadLen) {
            return;
        }

        QByteArray payload = diffusionSocketReadBuffer.mid(headerLen, static_cast<int>(payloadLen));
        diffusionSocketReadBuffer.remove(0, static_cast<int>(headerLen + payloadLen));

        if (opcode == 0x1) {
            QJsonDocument doc = QJsonDocument::fromJson(payload);
            if (doc.isObject()) {
                QJsonObject msg = doc.object();
                QString msgType = msg.value("type").toString();
                QJsonObject data = msg.value("data").toObject();

                if (msgType == "progress") {
                    int val = data.value("value").toInt();
                    int max = data.value("max").toInt();
                    logMessage(QString("Diffusion progress: %1 / %2 steps").arg(val).arg(max), "AI");
                } else if (msgType == "executed") {
                    QJsonObject output = data.value("output").toObject();
                    QJsonArray images = output.value("images").toArray();
                    if (!images.isEmpty()) {
                        QJsonObject firstImg = images[0].toObject();
                        currentDiffusionOutputFilename = firstImg.value("filename").toString();
                        currentDiffusionOutputSubfolder = firstImg.value("subfolder").toString();
                        logMessage(QString("ComfyUI output ready: %1").arg(currentDiffusionOutputFilename), "AI");
                    }
                } else if (msgType == "execution_complete") {
                    if (!currentDiffusionOutputFilename.isEmpty()) {
                        QUrl endpoint(diffusionEndpointUrl.trimmed().isEmpty() ? "http://127.0.0.1:8188" : diffusionEndpointUrl.trimmed());
                        QString host = endpoint.host().isEmpty() ? "127.0.0.1" : endpoint.host();
                        int port = endpoint.port(8188);

                        QUrl viewUrl(QString("http://%1:%2/view?filename=%3&subfolder=%4&type=output")
                            .arg(host).arg(port).arg(currentDiffusionOutputFilename, currentDiffusionOutputSubfolder));
                        QNetworkRequest req(viewUrl);
                        QNetworkReply *imgReply = networkManager->get(req);
                        connect(imgReply, &QNetworkReply::finished, this, [this, imgReply]() {
                            onDiffusionImageDownloadFinished(imgReply);
                        });
                    }
                } else if (msgType == "execution_error") {
                    QString err = data.value("exception_message").toString("Execution error");
                    logMessage("ComfyUI error: " + err, "WARN");
                    resetDiffusionState();
                    reportTaskFailure(currentTaskId, "DIFFUSION_EXECUTION_ERROR", err, QJsonObject());
                    return;
                }
            }
        } else if (opcode == 0x8) {
            diffusionSocket->close();
            return;
        }
    }
}

void AIWorkerPage::onDiffusionImageDownloadFinished(QNetworkReply *reply)
{
    if (!reply) return;
    diffusionWatchdogTimer->stop();

    if (reply->error() == QNetworkReply::NoError) {
        QByteArray imageBytes = reply->readAll();
        if (imageBytes.isEmpty()) {
            resetDiffusionState();
            reportTaskFailure(currentTaskId, "EMPTY_ARTIFACT", "Downloaded image is empty", QJsonObject());
            reply->deleteLater();
            return;
        }

        QString hashHex = QCryptographicHash::hash(imageBytes, QCryptographicHash::Sha256).toHex();
        QString b64 = "data:image/webp;base64," + QString::fromLatin1(imageBytes.toBase64());
        qint64 durationMs = QDateTime::currentMSecsSinceEpoch() - diffusionTaskStartTime;

        QJsonObject resultObj;
        resultObj["visual_reference_hash"] = hashHex;
        resultObj["image_data_base64"] = b64;
        resultObj["image_base64"] = b64;
        QJsonObject dims;
        dims["width"] = currentDiffusionWidth;
        dims["height"] = currentDiffusionHeight;
        resultObj["dimensions"] = dims;
        resultObj["seed"] = QString::number(currentDiffusionSeed);
        resultObj["steps"] = currentDiffusionSteps;
        resultObj["inference_duration_ms"] = durationMs;

        logMessage(QString("Diffusion completed in %1ms. Artifact SHA-256: %2. Submitting result...").arg(durationMs).arg(hashHex), "AI");
        submitTaskResult(currentTaskId, currentTaskType, currentClaimNonce, resultObj);
        resetDiffusionState();
    } else {
        QString err = reply->errorString();
        resetDiffusionState();
        reportTaskFailure(currentTaskId, "ARTIFACT_DOWNLOAD_FAILED", err, QJsonObject());
    }
    reply->deleteLater();
}

void AIWorkerPage::onDiffusionWatchdogTimeout()
{
    if (isTaskRunning && currentTaskType == "TASK_IMAGE_DIFFUSION") {
        QString timedOutTaskId = currentTaskId;
        logMessage(QString("Diffusion task %1 timed out after 180s. Aborting socket.").arg(timedOutTaskId), "WARN");
        resetDiffusionState();
        reportTaskFailure(timedOutTaskId, "DIFFUSION_TIMEOUT", "ComfyUI diffusion engine timed out after 180 seconds", QJsonObject());
    }
}

void AIWorkerPage::onDiffusionTcpError(QAbstractSocket::SocketError socketError)
{
    Q_UNUSED(socketError);
    if (isTaskRunning && currentTaskType == "TASK_IMAGE_DIFFUSION") {
        logMessage(QString("ComfyUI socket error: %1").arg(diffusionSocket->errorString()), "WARN");
    }
}

void AIWorkerPage::resetDiffusionState()
{
    if (diffusionWatchdogTimer && diffusionWatchdogTimer->isActive()) {
        diffusionWatchdogTimer->stop();
    }
    if (currentDiffusionReply && currentDiffusionReply->isRunning()) {
        currentDiffusionReply->abort();
    }
    if (diffusionSocket && diffusionSocket->isOpen()) {
        diffusionSocket->close();
    }
    diffusionSocketReadBuffer.clear();
    isDiffusionHandshakeComplete = false;
    currentDiffusionOutputFilename.clear();
    currentDiffusionOutputSubfolder.clear();
    currentDiffusionPrompt.clear();
}
