#include "mainwindow.h"
#include "ui_mainwindow.h"

#include <QDebug>
#include <QDesktopServices>
#include <QCollator>
#include <QCloseEvent>
#include <QDateTime>
#include <QFileDialog>
#include <QFont>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QModelIndexList>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVector>
#include <QVersionNumber>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

#include <libvideo2x/logger_manager.h>
#include <libvideo2x/resume.h>
#include <libvideo2x/version.h>
#include <vulkan/vulkan.h>

#include "aboutdialog.h"
#include "filedroptableview.h"
#include "preferencesdialog.h"
#include "qttexteditsink.h"
#include "taskconfigdialog.h"
#include "utils.h"

#define FILE_NAME_COLUMN 0
#define PROCESSOR_COLUMN 1
#define PROGRESS_BAR_COLUMN 2
#define EDIT_BUTTON_COLUMN 3
#define DELETE_BUTTON_COLUMN 4

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
{
    ui->setupUi(this);

    // Initialize logger
    std::shared_ptr<QtTextEditSink> loggerSink = std::make_shared<QtTextEditSink>();
    loggerSink->setTextEdit(ui->logsTextEdit);
    std::vector<spdlog::sink_ptr> sinks = {loggerSink};
    video2x::logger_manager::LoggerManager::instance()
        .reconfigure_logger("video2x", sinks, "[%Y-%m-%d %H:%M:%S] [%^%l%$] %v");

    video2x::logger_manager::LoggerManager::instance().hook_ffmpeg_logging();
    video2x::logger()->info("Initializing Video2X Qt6 {}", LIBVIDEO2X_VERSION_STRING);

    // Dynamically set the Window title + library version
    setWindowTitle("Video2X Qt6 " + QString::fromUtf8(LIBVIDEO2X_VERSION_STRING));
    ui->statusbar->showMessage(tr("Status: ") + tr("idle"));

    // Set default component visibility
    ui->updateCommandLinkButton->setVisible(false);
    ui->neverShowUpdatePushButton->setVisible(false);
    ui->closeUpdatePushButton->setVisible(false);

    ui->statsFrame->setVisible(false);
    ui->logsDockWidget->setVisible(false);

    ui->pausePushButton->setVisible(false);
    ui->resumePushButton->setVisible(false);
    ui->abortPushButton->setVisible(false);

    // Connect the QTableView filesDropped signal to the handler
    connect(ui->tasksTableView,
            &FileDropTableView::filesDropped,
            this,
            &MainWindow::handleFilesDropped);
    connect(ui->tasksTableView,
            &FileDropTableView::rowMoveRequested,
            this,
            &MainWindow::moveTaskRow);

    // Processing started signal handler
    connect(this, &MainWindow::processingStarted, this, [this]() {
        // Initialize task status variables
        m_currentVideoIndex = 0;
        m_procStarted = true;
        m_procAborted = false;
        m_hasErrors = false;

        ui->tasksTableView->setDragEnabled(false);
        ui->startPushButton->setVisible(false);
        ui->pausePushButton->setVisible(true);
        ui->abortPushButton->setVisible(true);

        if (m_prefManager.getPreferences().autoShowStats) {
            ui->statsFrame->setVisible(true);
        }
    });

    // Processing paused signal handler
    connect(this, &MainWindow::processingPaused, this, [this]() {
        ui->pausePushButton->setVisible(false);
        ui->resumePushButton->setVisible(true);

        QProgressBar *progressBar = getCurrentProgressBar();
        if (progressBar != nullptr) {
            setProgressBarColor(progressBar, "orange");
            progressBar->setFormat("%v/%m (%p%)");
        }

        ui->statusbar->showMessage(tr("Status: ") + tr("paused"));
    });

    // Processing resumed signal handler
    connect(this, &MainWindow::processingResumed, this, [this]() {
        ui->resumePushButton->setVisible(false);
        ui->pausePushButton->setVisible(true);

        QProgressBar *progressBar = getCurrentProgressBar();
        if (progressBar != nullptr) {
            setProgressBarColor(progressBar, "palette(highlight)");
            progressBar->setFormat("%v/%m (%p%)");
        }

#ifdef _WIN32
        QString fileName = QString::fromStdWString(
            m_currentTaskProcessor->getTaskConfigs().inFname.wstring());
#else
        QString fileName = QString::fromStdString(
            m_currentTaskProcessor->getTaskConfigs().inFname.string());
#endif

        ui->statusbar->showMessage(tr("Status: ") + fileName);
    });

    // Processing stopped signal handler
    connect(this, &MainWindow::processingStopped, this, [this]() {
        if (m_procAborted) {
            QMessageBox::warning(this,
                                 tr("Processing Aborted"),
                                 tr("Video processing was aborted."));
        } else if (m_hasErrors) {
            QMessageBox::warning(
                this,
                tr("Processing Finished"),
                tr("Video processing finished with errors. See logs for more information."));
        } else {
            QTimer::singleShot(0, this, [this]() {
                // Perform the specified on-finish action
                switch (m_prefManager.getPreferences().actionWhenDone) {
                case Video2XPreferences::ActionWhenDone::DoNothing:
                default:
                    break;
                case Video2XPreferences::ActionWhenDone::Shutdown:
                    systemShutdown();
                    break;
                case Video2XPreferences::ActionWhenDone::Sleep:
                    systemSleep();
                    break;
                case Video2XPreferences::ActionWhenDone::Hibernate:
                    systemHibernate();
                    break;
                }
            });

            QMessageBox::information(this,
                                     tr("Processing Finished"),
                                     tr("All videos have been processed successfully."));
        }

        m_currentTaskProcessor = nullptr;
        m_procStarted = false;
        m_timer.stop();

        ui->tasksTableView->setDragEnabled(true);
        ui->pausePushButton->setVisible(false);
        ui->resumePushButton->setVisible(false);
        ui->abortPushButton->setVisible(false);
        ui->startPushButton->setVisible(true);

        ui->statusbar->showMessage(tr("Status: ") + tr("idle"));
        if (m_closePending) {
            QTimer::singleShot(0, this, &QWidget::close);
        }
    });

    // Load the configs
    m_prefManager.loadPreferences();
    Video2XPreferences pref = m_prefManager.getPreferences();

    // Initialize translator
    changeLanguage(pref.translation);

    // Ask the user if the application should prompt for updates
    if (!pref.checkUpdates.has_value()) {
        QMessageBox::StandardButton reply = QMessageBox::question(
            this,
            tr("Automatic Updates"),
            tr("Would you like the application to automatically check for updates?"),
            QMessageBox::Yes | QMessageBox::No);

        pref = m_prefManager.getPreferences();
        pref.checkUpdates = reply == QMessageBox::Yes;
        m_prefManager.setPreferences(pref);
        m_prefManager.savePreferences();

        if (reply == QMessageBox::Yes) {
            checkUpdate();
        }
    }

    // Check for available upgrades
    if (pref.checkUpdates.value()) {
        checkUpdate();
    }

    // Setup tasks table model
    m_taskTableModel = new QStandardItemModel(this);
    updateTaskTableHeaders();
    ui->tasksTableView->setModel(m_taskTableModel);

    // Set table column width after initialization completes
    QTimer::singleShot(0, this, [this]() {
        auto *header = ui->tasksTableView->horizontalHeader();

        header->setCascadingSectionResizes(true);
        header->setSectionsClickable(true);

        // Stretch the first three columns to fill all remaining horizontal space
        header->setSectionResizeMode(FILE_NAME_COLUMN, QHeaderView::Stretch);
        header->setSectionResizeMode(PROCESSOR_COLUMN, QHeaderView::Stretch);
        header->setSectionResizeMode(PROGRESS_BAR_COLUMN, QHeaderView::Stretch);

        // Fix the button columns to 60 px
        header->setSectionResizeMode(EDIT_BUTTON_COLUMN, QHeaderView::Fixed);
        ui->tasksTableView->setColumnWidth(EDIT_BUTTON_COLUMN, 60);

        header->setSectionResizeMode(DELETE_BUTTON_COLUMN, QHeaderView::Fixed);
        ui->tasksTableView->setColumnWidth(DELETE_BUTTON_COLUMN, 60);
    });

// Check if the required VC runtime is installed
#ifdef _WIN32
    if (!isVCRuntimeRequirementMet()) {
        execWarningMessage(tr(
            "The Visual C++ Redistributable is either not installed or the installed version does "
            "not meet the minimum required version (v14.42).\n\nThis may cause the software to "
            "function improperly. Please update to the latest version to ensure compatibility."));
    }
#endif
}

MainWindow::~MainWindow()
{
    delete ui;
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (!m_procStarted) {
        event->accept();
        return;
    }
    if (!m_closePending
        && QMessageBox::question(
               this,
               tr("Exit Video2X"),
               tr("Processing is active. Stop after publishing a safe checkpoint and exit?"),
               QMessageBox::Yes | QMessageBox::No,
               QMessageBox::No)
               != QMessageBox::Yes) {
        event->ignore();
        return;
    }
    m_closePending = true;
    on_abortPushButton_clicked();
    event->ignore();
}

void MainWindow::on_actionExit_triggered()
{
    close();
}

void MainWindow::on_actionPreferences_triggered()
{
    PreferencesDialog prefDialog(this, m_prefManager);

    // Populate the dialog with the current preferences
    prefDialog.setPreferences(m_prefManager.getPreferences());

    if (prefDialog.exec() == QDialog::Accepted) {
        Video2XPreferences pref = prefDialog.getPreferences();
        m_prefManager.setPreferences(pref);
        m_prefManager.savePreferences();

        // Handle language change
        std::optional<QString> translation = m_prefManager.getPreferences().translation;
        if (translation.has_value()) {
            changeLanguage(translation.value());
        }
    }
}

void MainWindow::on_actionReportBugs_triggered()
{
    QDesktopServices::openUrl(QUrl("https://github.com/k4yt3x/video2x/issues/new/choose"));
}

void MainWindow::on_actionAbout_triggered()
{
    AboutDialog aboutDialog(this);
    aboutDialog.setVersionString("Video2X Qt6 " + QString::fromUtf8(LIBVIDEO2X_VERSION_STRING));
    aboutDialog.exec();
}

void MainWindow::on_updateCommandLinkButton_clicked()
{
    QDesktopServices::openUrl(QUrl("https://github.com/k4yt3x/video2x/releases/latest"));
}

void MainWindow::on_neverShowUpdatePushButton_clicked()
{
    ui->updateCommandLinkButton->setVisible(false);
    ui->neverShowUpdatePushButton->setVisible(false);
    ui->closeUpdatePushButton->setVisible(false);
    Video2XPreferences pref = m_prefManager.getPreferences();
    pref.checkUpdates = false;
    m_prefManager.setPreferences(pref);
    m_prefManager.savePreferences();
}

void MainWindow::on_closeUpdatePushButton_clicked()
{
    ui->updateCommandLinkButton->setVisible(false);
    ui->neverShowUpdatePushButton->setVisible(false);
    ui->closeUpdatePushButton->setVisible(false);
}

void MainWindow::on_logLevelComboBox_currentIndexChanged(int index)
{
    video2x::logger()->set_level(static_cast<spdlog::level::level_enum>(index));
}

void MainWindow::on_saveLogsAsPushButton_clicked()
{
    QString fileName = QFileDialog::getSaveFileName(this,
                                                    tr("Save Logs As"),
                                                    "video2x-qt6.log",
                                                    tr("Text Log Files (*.log);;All Files (*)"));
    if (fileName.isEmpty()) {
        return;
    }

    // Open the file for writing
    QFile logFile(fileName);
    if (!logFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
        execErrorMessage(tr("Cannot open log file %1 for writing: %2")
                             .arg(QFileInfo(fileName).fileName(), logFile.errorString()));
        return;
    }

    // Write the contents of the logsTextEdit to the file
    QTextStream out(&logFile);
    out << ui->logsTextEdit->toPlainText();
    logFile.close();

    // Show a success message
    QMessageBox::information(this,
                             tr("Save Logs"),
                             tr("Logs successfully saved to %1").arg(fileName));
}

void MainWindow::execErrorMessage(const QString &message)
{
    QMessageBox msgBox;
    msgBox.setIcon(QMessageBox::Critical);
    msgBox.setWindowTitle(tr("Error"));
    msgBox.setText(message);
    msgBox.setStandardButtons(QMessageBox::Ok);
    msgBox.exec();
}

void MainWindow::execWarningMessage(const QString &message)
{
    QMessageBox msgBox;
    msgBox.setIcon(QMessageBox::Warning);
    msgBox.setWindowTitle(tr("Warning"));
    msgBox.setText(message);
    msgBox.setStandardButtons(QMessageBox::Ok);
    msgBox.exec();
}

void MainWindow::updateTaskTableHeaders()
{
    if (m_taskTableModel != nullptr) {
        m_taskTableModel->setHorizontalHeaderLabels(
            QStringList() << tr("File Name") << tr("Processor") << tr("Progress") << tr("Edit")
                          << tr("Delete"));
    }
}

void MainWindow::checkUpdate()
{
    video2x::logger()->info("Checking for available updates...");

    // Create a network manager to handle the HTTP request
    auto *networkManager = new QNetworkAccessManager(this);

    // Prepare the API request to get the latest release info from GitHub
    QNetworkRequest apiRequest(QUrl("https://api.github.com/repos/k4yt3x/video2x/releases/latest"));
    apiRequest.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    // Send the GET request
    QNetworkReply *apiReply = networkManager->get(apiRequest);

    // Handle the API response
    connect(apiReply, &QNetworkReply::finished, this, [this, apiReply]() {
        // Check for network errors
        if (apiReply->error() != QNetworkReply::NoError) {
            video2x::logger()->error("Network error occurred while checking for updates: {}.",
                                     apiReply->errorString().toStdString());
            apiReply->deleteLater();
            return;
        }

        // Parse the JSON response
        QJsonDocument jsonResponse = QJsonDocument::fromJson(apiReply->readAll());
        if (jsonResponse.isNull() || !jsonResponse.isObject()) {
            video2x::logger()->error("Failed to parse JSON response while checking for updates.");
            apiReply->deleteLater();
            return;
        }

        // Extract the tag_name field (latest version) from the JSON response
        QJsonObject responseObject = jsonResponse.object();
        if (!responseObject.contains("tag_name")) {
            video2x::logger()->error(
                "No 'tag_name' field found in JSON response while checking for updates.");
            apiReply->deleteLater();
            return;
        }

        QString latestReleaseVersion = responseObject["tag_name"].toString();
        video2x::logger()->debug("Latest version on GitHub: {}.",
                                 latestReleaseVersion.toStdString());

        // Use QVersionNumber for SemVer parsing and comparison
        QVersionNumber latestVersion = QVersionNumber::fromString(latestReleaseVersion);
        QVersionNumber currentVersion = QVersionNumber::fromString(
            QString(LIBVIDEO2X_VERSION_STRING));

        if (!latestVersion.isNull() && !currentVersion.isNull()) {
            if (latestVersion > currentVersion) {
                ui->updateCommandLinkButton->setVisible(true);
                ui->neverShowUpdatePushButton->setVisible(true);
                ui->closeUpdatePushButton->setVisible(true);
                video2x::logger()->info("Upgrade available: {}.",
                                        latestReleaseVersion.toStdString());
            } else {
                video2x::logger()->info("No upgrades available.");
            }
        } else {
            video2x::logger()->error("Failed to parse version strings for comparison.");
        }

        // Clean up the reply object
        apiReply->deleteLater();
    });
}

void MainWindow::setDefaultProgressBarStyle(QProgressBar *progressBar)
{
    setProgressBarColor(progressBar, "palette(highlight)");
    progressBar->setMinimum(0);
    progressBar->setMaximum(1);
    progressBar->setValue(0);
    progressBar->setFormat(tr("Not yet processed"));
}

void MainWindow::setProgressBarColor(QProgressBar *progressBar, QString backgroundColor)
{
    progressBar->setStyleSheet(QString("QProgressBar {"
                                       "    border: 1px solid palette(shadow);"
                                       "    border-radius: 5px;"
                                       "    text-align: center;"
                                       "    padding: 1px;"
                                       "    background: palette(base);"
                                       "}"
                                       "QProgressBar::chunk {"
                                       "    border-radius: 5px;"
                                       "    margin: 1px;"
                                       "    background-color: %1;"
                                       "}")
                                   .arg(backgroundColor));
}

QProgressBar *MainWindow::getCurrentProgressBar()
{
    // Set the current job's progress bar to 100%
    QModelIndex progressBarIndex = m_taskTableModel->index(m_currentVideoIndex, PROGRESS_BAR_COLUMN);
    QWidget *widget = ui->tasksTableView->indexWidget(progressBarIndex);
    if (widget != nullptr) {
        return qobject_cast<QProgressBar *>(widget);
    }
    return nullptr;
}

QPushButton *MainWindow::getCurrentEditButton()
{
    // Set the current job's progress bar to 100%
    QModelIndex editButtonIndex = m_taskTableModel->index(m_currentVideoIndex, EDIT_BUTTON_COLUMN);
    QWidget *widget = ui->tasksTableView->indexWidget(editButtonIndex);
    if (widget != nullptr) {
        return qobject_cast<QPushButton *>(widget);
    }
    return nullptr;
}

QPushButton *MainWindow::getCurrentDeleteButton()
{
    // Set the current job's progress bar to 100%
    QModelIndex deleteButtonIndex = m_taskTableModel->index(m_currentVideoIndex,
                                                            DELETE_BUTTON_COLUMN);
    QWidget *widget = ui->tasksTableView->indexWidget(deleteButtonIndex);
    if (widget != nullptr) {
        return qobject_cast<QPushButton *>(widget);
    }
    return nullptr;
}

bool MainWindow::changeLanguage(const QString &locale)
{
    // Remove the currently installed translator
    qApp->removeTranslator(&m_translator);

    // Get the system locale
    QString locale_name = locale;
    if (locale == "system") {
        locale_name = QLocale::system().name();
    }

    // Apply the new translator
    if (m_translator.load(":/i18n/video2x-qt6_" + locale_name + ".qm")) {
        qApp->installTranslator(&m_translator);
    } else {
        execErrorMessage("Failed to load translation for locale: " + locale_name);
        video2x::logger()->error("Failed to load translation for locale: {}.",
                                 locale_name.toStdString());
        return false;
    }

    // Set the new UI font
    QFont mainWindowFont(getDefaultFontForLocale(locale));
    this->setFont(mainWindowFont);

    // Retranslate UI components and refresh styles
    ui->retranslateUi(this);
    updateTaskTableHeaders();
    qApp->processEvents();
    qApp->setStyle(QApplication::style());

    // Save translation settings to config
    Video2XPreferences pref = m_prefManager.getPreferences();
    pref.translation = locale;
    m_prefManager.setPreferences(pref);
    m_prefManager.savePreferences();
    return true;
}

void MainWindow::setTaskRowWidgets(int row, const TaskRowWidgetState &state)
{
    QStandardItem *fileNameItem = m_taskTableModel->item(row, FILE_NAME_COLUMN);
    if (fileNameItem == nullptr) {
        return;
    }

    QModelIndex progressIndex = m_taskTableModel->index(row, PROGRESS_BAR_COLUMN);
    QProgressBar *progressBar = new QProgressBar(ui->tasksTableView);
    if (state.progressFormat.isEmpty()) {
        setDefaultProgressBarStyle(progressBar);
    } else {
        progressBar->setMinimum(state.progressMinimum);
        progressBar->setMaximum(state.progressMaximum);
        progressBar->setValue(state.progressValue);
        progressBar->setFormat(state.progressFormat);
        progressBar->setStyleSheet(state.progressStyleSheet);
    }
    ui->tasksTableView->setIndexWidget(progressIndex, progressBar);

    QModelIndex editIndex = m_taskTableModel->index(row, EDIT_BUTTON_COLUMN);
    QPushButton *editButton = new QPushButton(ui->tasksTableView);
    editButton->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::MailMessageNew));
    editButton->setIconSize(QSize(14, 14));
    editButton->setFocusPolicy(Qt::NoFocus);
    editButton->setEnabled(state.editEnabled);
    ui->tasksTableView->setIndexWidget(editIndex, editButton);

    QModelIndex deleteIndex = m_taskTableModel->index(row, DELETE_BUTTON_COLUMN);
    QPushButton *deleteButton = new QPushButton(ui->tasksTableView);
    deleteButton->setIcon(QIcon::fromTheme(QIcon::ThemeIcon::EditDelete));
    deleteButton->setIconSize(QSize(14, 14));
    deleteButton->setFocusPolicy(Qt::NoFocus);
    deleteButton->setEnabled(state.deleteEnabled);
    ui->tasksTableView->setIndexWidget(deleteIndex, deleteButton);

    connect(editButton, &QPushButton::clicked, this, [this, fileNameItem]() {
        QModelIndex itemIndex = m_taskTableModel->indexFromItem(fileNameItem);
        if (!itemIndex.isValid()) {
            return;
        }

        QStandardItem *item = m_taskTableModel->item(itemIndex.row(), FILE_NAME_COLUMN);
        if (item == nullptr) {
            return;
        }

        QVariant var = item->data(Qt::UserRole + 1);
        if (var.isValid()) {
            TaskConfigDialog editDialog(this);
            editDialog.setWindowTitle(tr("Edit Task"));

            TaskConfig originalTaskConfig = var.value<TaskConfig>();
            editDialog.setTaskConfig(originalTaskConfig);

            if (editDialog.exec() != QDialog::Accepted) {
                return;
            }

            auto updatedTaskOpt = editDialog.getTaskConfig();
            if (!updatedTaskOpt.has_value()) {
                execErrorMessage(tr("Failed to parse task configs."));
                return;
            }
            TaskConfig updatedTask = updatedTaskOpt.value();
            updatedTask.inFname = originalTaskConfig.inFname;
            updatedTask.outFname = originalTaskConfig.outFname;

            m_taskTableModel->item(itemIndex.row(), PROCESSOR_COLUMN)
                ->setText(convertProcessorTypeToQString(updatedTask.procCfg.processor_type));

            item->setData(QVariant::fromValue(updatedTask), Qt::UserRole + 1);
        }
    });

    connect(deleteButton, &QPushButton::clicked, this, [this, fileNameItem]() {
        QModelIndex itemIndex = m_taskTableModel->indexFromItem(fileNameItem);
        if (!itemIndex.isValid()) {
            return;
        }

        int rowIndex = itemIndex.row();
        m_taskTableModel->removeRow(rowIndex);

        if (rowIndex < m_currentVideoIndex) {
            m_currentVideoIndex -= 1;
        }
    });
}

void MainWindow::moveTaskRow(int sourceRow, int destinationRow)
{
    if (m_procStarted || sourceRow < 0 || sourceRow >= m_taskTableModel->rowCount()) {
        return;
    }

    if (destinationRow < 0 || destinationRow > m_taskTableModel->rowCount()
        || destinationRow == sourceRow || destinationRow == sourceRow + 1) {
        return;
    }

    QVector<TaskRowWidgetState> widgetStates;
    widgetStates.reserve(m_taskTableModel->rowCount());
    for (int row = 0; row < m_taskTableModel->rowCount(); ++row) {
        TaskRowWidgetState state;

        QWidget *progressWidget = ui->tasksTableView->indexWidget(
            m_taskTableModel->index(row, PROGRESS_BAR_COLUMN));
        if (QProgressBar *progressBar = qobject_cast<QProgressBar *>(progressWidget)) {
            state.progressMinimum = progressBar->minimum();
            state.progressMaximum = progressBar->maximum();
            state.progressValue = progressBar->value();
            state.progressFormat = progressBar->format();
            state.progressStyleSheet = progressBar->styleSheet();
        }

        QWidget *editWidget = ui->tasksTableView->indexWidget(
            m_taskTableModel->index(row, EDIT_BUTTON_COLUMN));
        if (QPushButton *editButton = qobject_cast<QPushButton *>(editWidget)) {
            state.editEnabled = editButton->isEnabled();
        }

        QWidget *deleteWidget = ui->tasksTableView->indexWidget(
            m_taskTableModel->index(row, DELETE_BUTTON_COLUMN));
        if (QPushButton *deleteButton = qobject_cast<QPushButton *>(deleteWidget)) {
            state.deleteEnabled = deleteButton->isEnabled();
        }

        widgetStates.append(state);
    }

    for (int row = 0; row < m_taskTableModel->rowCount(); ++row) {
        ui->tasksTableView->setIndexWidget(m_taskTableModel->index(row, PROGRESS_BAR_COLUMN),
                                           nullptr);
        ui->tasksTableView->setIndexWidget(m_taskTableModel->index(row, EDIT_BUTTON_COLUMN),
                                           nullptr);
        ui->tasksTableView->setIndexWidget(m_taskTableModel->index(row, DELETE_BUTTON_COLUMN),
                                           nullptr);
    }

    int insertedRow = destinationRow;
    QList<QStandardItem *> rowItems = m_taskTableModel->takeRow(sourceRow);
    TaskRowWidgetState movedState = widgetStates.takeAt(sourceRow);
    if (sourceRow < destinationRow) {
        insertedRow -= 1;
    }

    m_taskTableModel->insertRow(insertedRow, rowItems);
    widgetStates.insert(insertedRow, movedState);

    for (int row = 0; row < m_taskTableModel->rowCount(); ++row) {
        setTaskRowWidgets(row, widgetStates[row]);
    }

    ui->tasksTableView->selectRow(insertedRow);
}

void MainWindow::handleFilesDropped(const QStringList &fileNames)
{
    QStringList resumeArtifacts;
    QStringList mediaFiles;
    for (const QString &fileName : fileNames) {
        const std::filesystem::path path =
#ifdef _WIN32
            std::filesystem::path(fileName.toStdWString());
#else
            std::filesystem::path(fileName.toStdString());
#endif
        if (QFileInfo(fileName).suffix().compare("v2xresume", Qt::CaseInsensitive) == 0
            || video2x::resume::is_resume_artifact(path)) {
            resumeArtifacts.append(fileName);
        } else {
            mediaFiles.append(fileName);
        }
    }

    if (!resumeArtifacts.isEmpty() && !mediaFiles.isEmpty()) {
        execErrorMessage(tr("Resume artifacts and normal media files cannot be added together."));
        return;
    }
    if (resumeArtifacts.size() > 1) {
        execErrorMessage(tr("Add one resume artifact at a time."));
        return;
    }
    if (resumeArtifacts.isEmpty()) {
        QCollator collator;
        // The C locale ignores numeric collation.
        if (collator.locale().language() == QLocale::C) {
            collator.setLocale(QLocale(QLocale::English));
        }
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
        std::sort(mediaFiles.begin(), mediaFiles.end(), [&collator](const QString &left,
                                                                   const QString &right) {
            const QString leftName = QFileInfo(left).fileName();
            const QString rightName = QFileInfo(right).fileName();
            const int naturalCompare = collator.compare(leftName, rightName);
            if (naturalCompare != 0) {
                return naturalCompare < 0;
            }
            const int caseCompare = QString::compare(leftName, rightName, Qt::CaseSensitive);
            return caseCompare != 0 ? caseCompare < 0
                                    : QString::compare(left, right, Qt::CaseSensitive) < 0;
        });
        addFilesWithConfig(mediaFiles);
        return;
    }

    const QString artifactName = resumeArtifacts.constFirst();
    const std::filesystem::path artifact =
#ifdef _WIN32
        std::filesystem::path(artifactName.toStdWString());
#else
        std::filesystem::path(artifactName.toStdString());
#endif
    video2x::resume::ResumeInfo info;
    std::string error;
    if (video2x::resume::inspect_resume_artifact(artifact, info, error) < 0) {
        execErrorMessage(tr("Invalid Video2X resume artifact: ")
                         + QString::fromStdString(error));
        return;
    }

    for (int row = 0; row < m_taskTableModel->rowCount(); ++row) {
        QStandardItem *item = m_taskTableModel->item(row, FILE_NAME_COLUMN);
        if (item == nullptr) {
            continue;
        }
        QVariant value = item->data(Qt::UserRole + 1);
        if (!value.isValid()) {
            continue;
        }
        const std::filesystem::path queuedArtifact = value.value<TaskConfig>().resumeArtifact;
        if (value.value<TaskConfig>().inFname == info.input_path) {
            execWarningMessage(tr("A task for this original input is already queued."));
            return;
        }
        std::error_code pathError;
        const bool sameArtifact =
            !queuedArtifact.empty()
            && (queuedArtifact == info.artifact_path
                || std::filesystem::equivalent(
                    queuedArtifact, info.artifact_path, pathError));
        if (sameArtifact) {
            execWarningMessage(tr("This resume workspace is already queued."));
            return;
        }
    }

    if (info.status == video2x::resume::Status::Completed) {
        execWarningMessage(tr("This resume workspace is already completed."));
        return;
    }

    const int64_t totalOutputFrames =
        info.processor_config.processor_type == video2x::processors::ProcessorType::RIFE
            && info.total_source_frames > 0
        ? info.total_source_frames
              + (info.total_source_frames - 1)
                    * (info.processor_config.frm_rate_mul - 1)
        : info.total_source_frames;
    const int64_t remainingFrames = std::max<int64_t>(
        0, totalOutputFrames - info.completed_output_frames);
    const QString inputPath =
#ifdef _WIN32
        QString::fromStdWString(info.input_path.wstring());
#else
        QString::fromStdString(info.input_path.string());
#endif
    const QString outputPath =
#ifdef _WIN32
        QString::fromStdWString(info.output_path.wstring());
#else
        QString::fromStdString(info.output_path.string());
#endif
    QString details =
        tr("Original input: %1\n"
           "Intended output: %2\n"
           "Mode: %3\n"
           "Processor: %4\n"
           "Model: %5\n"
           "Factor: %6\n"
           "Completed output frames: %7\n"
           "Remaining output frames: %8\n"
           "Last valid source checkpoint: %9\n"
           "Checkpoint time: %10")
            .arg(inputPath,
                 outputPath,
                 info.processor_config.processor_type == video2x::processors::ProcessorType::RIFE
                     ? tr("Interpolation")
                     : tr("Upscaling"),
                 QString::fromStdString(info.processor_name),
                 QString::fromStdString(info.model_name),
                 QString::number(
                     info.processor_config.processor_type
                             == video2x::processors::ProcessorType::RIFE
                         ? info.processor_config.frm_rate_mul
                         : info.processor_config.scaling_factor),
                 QString::number(info.completed_output_frames),
                 QString::number(remainingFrames),
                 QString::number(info.completed_source_frames),
                 QDateTime::fromSecsSinceEpoch(info.checkpoint_timestamp).toString(Qt::ISODate));

    QMessageBox dialog(QMessageBox::Question,
                       tr("Resume Video2X Task"),
                       details,
                       QMessageBox::NoButton,
                       this);
    QPushButton *resumeButton = dialog.addButton(tr("Resume"), QMessageBox::AcceptRole);
    QPushButton *restartButton = dialog.addButton(tr("Restart"), QMessageBox::DestructiveRole);
    QPushButton *cancelButton = dialog.addButton(tr("Cancel"), QMessageBox::RejectRole);
    dialog.exec();
    if (dialog.clickedButton() == nullptr || dialog.clickedButton() == cancelButton) {
        return;
    }
    if (dialog.clickedButton() == restartButton) {
        if (QMessageBox::question(
                this,
                tr("Restart Task"),
                tr("Delete all saved checkpoints and restart this task from the beginning?"),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No)
            != QMessageBox::Yes) {
            return;
        }
        if (video2x::resume::restart_resume_artifact(artifact, info, error) < 0) {
            execErrorMessage(tr("Failed to restart task: ") + QString::fromStdString(error));
            return;
        }
    } else if (dialog.clickedButton() != resumeButton) {
        return;
    }

    TaskConfig taskConfig;
    taskConfig.procCfg = info.processor_config;
    taskConfig.encCfg = info.encoder_config;
    taskConfig.vkDeviceIndex = info.vk_device_index;
    taskConfig.hwDeviceType = info.hw_device_type;
    taskConfig.inFname = info.input_path;
    taskConfig.outFname = info.output_path;
    taskConfig.resumeArtifact = info.artifact_path;
    taskConfig.outputSuffix =
#ifdef _WIN32
        QString::fromStdWString(info.output_path.extension().wstring());
#else
        QString::fromStdString(info.output_path.extension().string());
#endif
    addTask(taskConfig);
    if (m_procStarted) {
        ui->overallProgressBar->setMaximum(ui->overallProgressBar->maximum() + 1);
    }
}

void MainWindow::addTask(const TaskConfig &taskConfig)
{
    const QString inputPath =
#ifdef _WIN32
        QString::fromStdWString(taskConfig.inFname.wstring());
#else
        QString::fromStdString(taskConfig.inFname.string());
#endif
    for (int row = 0; row < m_taskTableModel->rowCount(); ++row) {
        QStandardItem *existingItem = m_taskTableModel->item(row, FILE_NAME_COLUMN);
        if (existingItem && existingItem->data(Qt::UserRole + 1).value<TaskConfig>().inFname
                                == taskConfig.inFname) {
            return;
        }
    }

    QStandardItem *fileNameItem = new QStandardItem(QFileInfo(inputPath).fileName());
    QStandardItem *processorItem = new QStandardItem(
        convertProcessorTypeToQString(taskConfig.procCfg.processor_type));
    QStandardItem *progressItem = new QStandardItem("0%");
    QStandardItem *editItem = new QStandardItem("Edit");
    m_taskTableModel->appendRow({fileNameItem, processorItem, progressItem, editItem});
    fileNameItem->setData(QVariant::fromValue(taskConfig), Qt::UserRole + 1);
    TaskRowWidgetState state;
    state.editEnabled = taskConfig.resumeArtifact.empty();
    setTaskRowWidgets(m_taskTableModel->rowCount() - 1, state);
}

void MainWindow::addFilesWithConfig(const QStringList &fileNames)
{
    if (fileNames.isEmpty()) {
        return;
    }

    // Show the dialog to configure TaskConfig for all files added
    TaskConfigDialog taskConfigDialog(this);

    // Set the output suffix based on the first input file's suffix
    // QFileInfo fileInfo = QFileInfo(fileNames[0]);
    // taskConfigDialog.setOutputSuffix("." + fileInfo.suffix());

    // Set the suffix and codec to PNG if the file is an image
    if (isImageFile(fileNames[0])) {
        taskConfigDialog.setOutputSuffix(".png");
        taskConfigDialog.setOutputCodec("png");
    }

    // Show the dialog and wait for it to return
    if (taskConfigDialog.exec() != QDialog::Accepted) {
        return;
    }

    // Get the TaskConfig struct from the dialog
    std::optional<TaskConfig> taskOpt = taskConfigDialog.getTaskConfig();
    if (!taskOpt.has_value()) {
        execErrorMessage(tr("An internal error occurred while parsing the task options."));
        return;
    }
    TaskConfig taskConfig = taskOpt.value();

    const int previousCount = m_taskTableModel->rowCount();
    // Add each file into the table and attach the TaskConfig
    for (const QString &fileName : fileNames) {
// Set the input file name to the selected file
#ifdef _WIN32
        taskConfig.inFname = std::filesystem::path(fileName.toStdWString());
#else
        taskConfig.inFname = std::filesystem::path(fileName.toStdString());
#endif
        addTask(taskConfig);
    }

    // Increase the total number of tasks
    if (m_procStarted) {
        const int added = m_taskTableModel->rowCount() - previousCount;
        ui->overallProgressBar->setMaximum(ui->overallProgressBar->maximum() + added);
    }
}

void MainWindow::addTasks()
{
    // Open a file dialog to select one or more files
    QStringList fileNames = QFileDialog::getOpenFileNames(this,
                                                          tr("Select Files"),
                                                          QString(),
                                                          tr("All Files (*.*)"));
    addFilesWithConfig(fileNames);
}

void MainWindow::deleteTasks()
{
    QModelIndexList selectedIndexes = ui->tasksTableView->selectionModel()->selectedRows();
    if (selectedIndexes.isEmpty()) {
        return;
    }

    // Sort the selected indexes in reverse order to prevent index shifting issues
    std::sort(selectedIndexes.rbegin(), selectedIndexes.rend());

    for (const QModelIndex &index : selectedIndexes) {
        // Skip if the selected video is being processed
        int rowIndex = index.row();
        if (m_procStarted && rowIndex == m_currentVideoIndex) {
            continue;
        }

        m_taskTableModel->removeRow(rowIndex);

        if (rowIndex < m_currentVideoIndex) {
            m_currentVideoIndex -= 1;
        }
    }
}

void MainWindow::clearTasks()
{
    for (int row = m_taskTableModel->rowCount() - 1; row >= 0; --row) {
        if (m_procStarted && row == m_currentVideoIndex) {
            continue;
        }

        m_taskTableModel->removeRow(row);

        if (row < m_currentVideoIndex) {
            m_currentVideoIndex -= 1;
        }
    }
}

void MainWindow::on_actionAddTasks_triggered()
{
    addTasks();
}

void MainWindow::on_actionRemoveSelectedTasks_triggered()
{
    deleteTasks();
}

void MainWindow::on_actionClearAllTasks_triggered()
{
    clearTasks();
}

void MainWindow::on_toggleStatsPushButton_clicked()
{
    ui->statsFrame->setVisible(!ui->statsFrame->isVisible());
}

void MainWindow::on_toggleLogsPushButton_clicked()
{
    ui->logsDockWidget->setVisible(!ui->logsDockWidget->isVisible());
}

void MainWindow::on_startPushButton_clicked()
{
    // Check if the task queue is empty
    if (m_taskTableModel->rowCount() == 0) {
        execWarningMessage(tr("The task queue is empty!"));
        video2x::logger()->warn("Processing aborted: task queue is empty.");
        return;
    }

    // Set the overall progress bar maximum based on the number of tasks
    ui->overallProgressBar->setMaximum(m_taskTableModel->rowCount());
    ui->overallProgressBar->setValue(0);

    emit processingStarted();
    processNextVideo();
}

void MainWindow::on_pausePushButton_clicked()
{
    if (m_currentTaskProcessor != nullptr) {
        video2x::VideoProcessor *videoProcessor = m_currentTaskProcessor->getVideoProcessor();
        {
            if (videoProcessor != nullptr) {
                videoProcessor->pause();
                m_timer.pause();
                emit processingPaused();
            }
        }
    }
}

void MainWindow::on_resumePushButton_clicked()
{
    if (m_currentTaskProcessor != nullptr) {
        video2x::VideoProcessor *videoProcessor = m_currentTaskProcessor->getVideoProcessor();
        {
            if (videoProcessor != nullptr) {
                videoProcessor->resume();
                m_timer.resume();
                emit processingResumed();
            }
        }
    }
}

void MainWindow::on_abortPushButton_clicked()
{
    if (!m_procStarted || !m_currentTaskProcessor) {
        return;
    }
    m_procAborted = true;
    auto *processor = m_currentTaskProcessor->getVideoProcessor();
    if (processor->get_state() == video2x::VideoProcessorState::Idle) {
        // The backend sets Running at startup, overwriting an earlier abort.
        QTimer::singleShot(10, this, &MainWindow::on_abortPushButton_clicked);
        return;
    }
    processor->abort();
    m_timer.pause();
}

void MainWindow::on_videoProcessingFinished(bool retValue, std::filesystem::path inputFilePath)
{
    // Set the current job's progress bar to 100%
    QProgressBar *progressBar = getCurrentProgressBar();

    if (progressBar != nullptr) {
        if (m_procAborted || retValue != 0) {
            setProgressBarColor(progressBar, "red");
            QString statusMsg = m_procAborted ? tr("Aborted") : tr("Failed");
            if (progressBar->value() == 0 && progressBar->maximum() == 1) {
                progressBar->setMinimum(0);
                progressBar->setMaximum(1);
                progressBar->setValue(1);
                progressBar->setFormat(statusMsg);
            } else {
                progressBar->setFormat(QString("%v/%m (%p%) - %1").arg(statusMsg));
            }
        } else {
            setProgressBarColor(progressBar, "green");
            progressBar->setMaximum(progressBar->value());
            progressBar->setFormat("%v/%m (%p%)");
        }
    }

    // Keep interrupted tasks bound to their saved settings. A completed task can run again.
    auto *item = m_taskTableModel->item(m_currentVideoIndex, FILE_NAME_COLUMN);
    TaskConfig task = item->data(Qt::UserRole + 1).value<TaskConfig>();
    if (!retValue || !video2x::resume::is_resume_artifact(task.resumeArtifact)) {
        task.outFname.clear();
        task.resumeArtifact.clear();
        item->setData(QVariant::fromValue(task), Qt::UserRole + 1);
    }
    getCurrentEditButton()->setEnabled(task.resumeArtifact.empty());
    getCurrentDeleteButton()->setEnabled(true);

    // Update the overall progress bar
    ui->overallProgressBar->setValue(ui->overallProgressBar->value() + 1);

    // Check the result of the video processing
    if (retValue && !m_procAborted) {
        m_hasErrors = true;
#ifdef _WIN32
        std::wstring inputFilePathStr = inputFilePath.wstring();
#else
        std::string inputFilePathStr = inputFilePath.string();
#endif
    }

    // Clean up memory for the worker and the thread
    QObject *senderObj = sender();
    TaskProcessor *worker = qobject_cast<TaskProcessor *>(senderObj);
    if (worker) {
        m_currentTaskProcessor = nullptr;
        QThread *thread = worker->thread();
        thread->quit();
        thread->wait();
        thread->deleteLater();
    }

    // Remove the finished task from the table
    if (m_prefManager.getPreferences().removeFinishedTasks && !retValue && !m_procAborted) {
        m_taskTableModel->removeRow(m_currentVideoIndex);
    } else {
        m_currentVideoIndex++;
    }

    // Process the next video
    processNextVideo();
}

void MainWindow::on_progressUpdate(int totalFrames, int processedFrames, int recoveredFrames)
{
    video2x::logger()->debug("Processing frames: {}/{} ({:.2f}%).",
                             processedFrames,
                             totalFrames,
                             static_cast<float>(processedFrames) / static_cast<float>(totalFrames)
                                 * 100);

    // Get the progress bar for the current row
    QProgressBar *progressBar = getCurrentProgressBar();

    // Set progress bar value to the number of processed frames
    if (progressBar != nullptr) {
        progressBar->setMaximum(totalFrames);
        progressBar->setValue(processedFrames);
        progressBar->setFormat(
            recoveredFrames > 0
                ? tr("Recovered %1 | %v/%m (%p%)").arg(recoveredFrames)
                : QString("%v/%m (%p%)"));
    }

    // Get elapsed time
    int64_t elapsedMilliseconds = m_timer.getElapsedTime();

    // Calculate average frames per second
    const int newlyProcessedFrames = std::max(0, processedFrames - recoveredFrames);
    double elapsedSecondsPerFrame =
        elapsedMilliseconds > 0
            ? newlyProcessedFrames / (static_cast<double>(elapsedMilliseconds) / 1000)
            : 0;
    QString elapsedSecondsString = QString::number(elapsedSecondsPerFrame, 'f', 4);
    ui->framesPerSecondLabel->setText(elapsedSecondsString);

    // Convert to hours, minutes, and seconds
    int hours = elapsedMilliseconds / (1000 * 60 * 60);
    int minutes = (elapsedMilliseconds / (1000 * 60)) % 60;
    int seconds = (elapsedMilliseconds / 1000) % 60;

    // Format the time as HH:mm:ss
    QString elapsedString = QString("%1:%2:%3")
                                .arg(hours, 2, 10, QChar('0'))
                                .arg(minutes, 2, 10, QChar('0'))
                                .arg(seconds, 2, 10, QChar('0'));

    // Set the text for the time elapsed label
    ui->timeElapsedLabel->setText(elapsedString);

    // Calculate average time per frame (in milliseconds)
    double avgTimePerFrame = newlyProcessedFrames > 0
                                 ? static_cast<double>(elapsedMilliseconds) / newlyProcessedFrames
                                 : 0;

    // Calculate remaining frames
    int remainingFrames = totalFrames - processedFrames;

    // Estimate remaining time in milliseconds
    double remainingMilliseconds = newlyProcessedFrames > 0 ? avgTimePerFrame * remainingFrames : 0;

    // Check if remaining time is greater than one day or negative
    const double millisecondsInADay = 24 * 60 * 60 * 1000;
    QString remainingString;

    if (newlyProcessedFrames == 0) {
        remainingString = "?";
    } else if (remainingMilliseconds >= millisecondsInADay) {
        // If remaining time is greater than one day
        int remainingDays = static_cast<int>(remainingMilliseconds / millisecondsInADay);
        if (remainingDays < 0) {
            remainingString = "?";
        } else {
            remainingString = QString::number(remainingDays);
        }
        if (remainingDays == 1) {
            remainingString += tr(" day");
        } else {
            remainingString += tr(" days");
        }
    } else {
        // Convert to hours, minutes, and seconds
        int remainingMillisecondsInt = static_cast<int>(remainingMilliseconds);
        int hoursRemaining = remainingMillisecondsInt / (1000 * 60 * 60);
        int minutesRemaining = (remainingMillisecondsInt / (1000 * 60)) % 60;
        int secondsRemaining = (remainingMillisecondsInt / 1000) % 60;

        // Format the time as HH:mm:ss
        remainingString = QString("%1:%2:%3")
                              .arg(hoursRemaining, 2, 10, QChar('0'))
                              .arg(minutesRemaining, 2, 10, QChar('0'))
                              .arg(secondsRemaining, 2, 10, QChar('0'));
    }

    // Set the text for the time remaining label
    ui->timeRemainingLabel->setText(remainingString);
}

void MainWindow::processNextVideo()
{
    // Check if we have reached the end of the tasks or if the process was aborted
    if (m_closePending || m_procAborted || m_currentVideoIndex >= m_taskTableModel->rowCount()) {
        // Video processing ended
        emit processingStopped();
        return;
    }

    // Get the current task's progress bar
    QProgressBar *progressBar = getCurrentProgressBar();

    // Set the progress bar's style
    if (progressBar != nullptr) {
        progressBar->setValue(0);
        setDefaultProgressBarStyle(progressBar);
        progressBar->setFormat("%v/%m (%p%)");
    }

    getCurrentEditButton()->setEnabled(false);
    getCurrentDeleteButton()->setEnabled(false);

    // Start timer
    m_timer.start();

    // Retrieve the TaskConfigs from the model
    QStandardItem *item = m_taskTableModel->item(m_currentVideoIndex, 0);
    if (item == nullptr) {
        // No valid item means no task or an error—just consider processing complete
        emit processingStopped();
        return;
    }

    QVariant var = item->data(Qt::UserRole + 1);
    if (!var.isValid()) {
        // If no valid TaskConfigs is stored, consider it done
        emit processingStopped();
        return;
    }

    TaskConfig taskConfig = var.value<TaskConfig>();

    // Use the inFname from the task configs
#ifdef _WIN32
    QString inputFileName = QString::fromStdWString(taskConfig.inFname.wstring());
#else
    QString inputFileName = QString::fromStdString(taskConfig.inFname.string());
#endif
    ui->statusbar->showMessage(tr("Status: ") + tr("Processing file ") + inputFileName);

    // Preserve the validated destination for resumed tasks.
    if (taskConfig.outFname.empty()) {
        std::optional<QString> outputFilePath = generateNewFileName(inputFileName,
                                                                    taskConfig.procCfg.processor_type,
                                                                    taskConfig.outputSuffix);
        if (!outputFilePath.has_value()) {
            execErrorMessage(tr("Failed to generate output file name for file: ") + inputFileName);
            return;
        }
#ifdef _WIN32
        taskConfig.outFname = std::filesystem::path(outputFilePath.value().toStdWString());
#else
        taskConfig.outFname = std::filesystem::path(outputFilePath.value().toStdString());
#endif
    }
    if (taskConfig.resumeArtifact.empty()) {
        taskConfig.resumeArtifact = taskConfig.outFname;
        taskConfig.resumeArtifact += video2x::resume::ARTIFACT_EXTENSION;
    }
    item->setData(QVariant::fromValue(taskConfig), Qt::UserRole + 1);

    // Create the worker and thread
    TaskProcessor *taskProcessor = new TaskProcessor(taskConfig);
    m_currentTaskProcessor = taskProcessor;
    QThread *workerThread = new QThread;

    // Move the worker to the thread
    taskProcessor->moveToThread(workerThread);

    // Connect signals and slots
    connect(workerThread, &QThread::finished, taskProcessor, &QObject::deleteLater);
    connect(workerThread, &QThread::started, taskProcessor, &TaskProcessor::on_processVideo);
    connect(taskProcessor, &TaskProcessor::on_progressUpdated, this, &MainWindow::on_progressUpdate);
    connect(taskProcessor,
            &TaskProcessor::on_processingFinished,
            this,
            &MainWindow::on_videoProcessingFinished);

    // Start the thread
    workerThread->start();
}
