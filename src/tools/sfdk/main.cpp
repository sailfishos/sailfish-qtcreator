/****************************************************************************
**
** Copyright (C) 2019 Jolla Ltd.
** Copyright (C) 2019 Open Mobile Platform LLC.
** Contact: http://jolla.com/
**
** This file is part of Qt Creator.
**
** GNU Lesser General Public License Usage
** Alternatively, this file may be used under the terms of the GNU Lesser
** General Public License version 2.1 as published by the Free Software
** Foundation and appearing in the file LICENSE.LGPL included in the
** packaging of this file.  Please review the following information to
** ensure the GNU Lesser General Public License version 2.1 requirements
** will be met: http://www.gnu.org/licenses/old-licenses/lgpl-2.1.html.
**
** Other Usage
**
** Alternatively, this file may be used in accordance with the terms and
** conditions contained in a signed written agreement between you and Digia.
**
****************************************************************************/

#include "command.h"

#include "commandlineparser.h"
#include "configuration.h"
#include "dispatch.h"
#include "sdkmanager.h"
#include "session.h"
#include "sfdkconstants.h"
#include "sfdkglobal.h"
#include "task.h"
#include "textutils.h"

#include <app/app_version.h>
#include <ssh/sshsettings.h>
#include <utils/algorithm.h>
#include <utils/environment.h>
#include <utils/fileutils.h>
#include <utils/temporarydirectory.h>

#include <QCoreApplication>
#include <QDebug>
#include <QDirIterator>
#include <QFile>
#include <QSettings>
#include <QTextCodec>
#include <QTimer>
#include <QTranslator>

using namespace Sfdk;

namespace {
const char MODULES_PATH[] = "sfdk/modules";
const char VERSION_FILE_PATH[] = "sdk-release";
}

void initQSsh()
{
    // See ProjectExplorerPlugin::extensionsInitialized()
    QSettings qtcSettings{QLatin1String(Core::Constants::IDE_SETTINGSVARIANT_STR),
            QLatin1String(Core::Constants::IDE_CASED_ID)};
    QSsh::SshSettings::loadSettings(&qtcSettings);
    const QString gitBinary = qtcSettings.value("Git/BinaryPath", "git")
        .toString();
    const QStringList rawGitSearchPaths = qtcSettings.value("Git/Path")
        .toString().split(':', Qt::SkipEmptyParts);
    const auto searchPathRetriever = [=] {
        Utils::FilePaths searchPaths;
        const QString libexecPath = QDir::cleanPath(QCoreApplication::applicationDirPath() + '/'
                + RELATIVE_LIBEXEC_PATH);
        searchPaths << Utils::FilePath::fromString(libexecPath);
        if (Utils::HostOsInfo::isWindowsHost()) {
            const Utils::FilePaths gitSearchPaths = Utils::transform(rawGitSearchPaths,
                    [](const QString &rawPath) { return Utils::FilePath::fromString(rawPath); });
            const Utils::FilePath fullGitPath = Utils::Environment::systemEnvironment()
                    .searchInPath(gitBinary, gitSearchPaths);
            if (!fullGitPath.isEmpty()) {
                searchPaths << fullGitPath.parentDir()
                            << fullGitPath.parentDir().parentDir() + "/usr/bin";
            }
        }
        return searchPaths;
    };
    QSsh::SshSettings::setExtraSearchPathRetriever(searchPathRetriever);
}

int main(int argc, char **argv)
{
    // Avoid redirecting output to system logs, which happens (not only) when
    // sfdk is invoked by GUI applications on Windows.
    if (qEnvironmentVariableIsEmpty("QT_FORCE_STDERR_LOGGING"))
        qputenv("QT_FORCE_STDERR_LOGGING", "1");

    QCoreApplication app(argc, argv);
    app.setOrganizationName(QLatin1String(Core::Constants::IDE_SETTINGSVARIANT_STR));
    app.setApplicationName(Constants::APP_ID);

    qSetMessagePattern(
            "%{if-category}%{category}: %{endif}"
            "["
            "%{if-debug}D%{endif}"
            "%{if-info}I%{endif}"
            "%{if-warning}W%{endif}"
            "%{if-critical}C%{endif}"
            "%{if-fatal}F%{endif}"
            "] "
            "%{message}");

#ifdef Q_OS_WIN
    // Use utf-8 as Qt's locale codec because this is the encoding used in
    // communication with the VMs and devices. This affects locale-dependent
    // conversions (e.g. fromLocal8Bit/toLocal8Bit).
    QTextCodec::setCodecForLocale(QTextCodec::codecForName("UTF-8"));

    // Under native Windows console (this is also the case of Windows Terminal)
    // one needs to ensure an unicode capable font is used (seems to be the
    // default nowadays) and set the right codepage using e.g. `chcp 65001`. Do
    // the latter automatically here. Note that the effect is global, so allow
    // to opt out.
    if (qEnvironmentVariableIsEmpty(Constants::NO_CHCP_ENV_VAR))
        setWindowsConsoleCpUtf8();
#endif

    Utils::TemporaryDirectory::setMasterTemporaryDirectory(
            QDir::tempPath() + "/" + Constants::APP_ID + "-XXXXXX");

    const QString resourcePath = QDir::cleanPath(app.applicationDirPath() + '/'
            + RELATIVE_DATA_PATH);

    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, resourcePath);

#ifdef Q_OS_WIN
    {
        // See Qt Creator's main
        QDir rootDir = app.applicationDirPath();
        rootDir.cdUp();
        QString mySettingsPath = QDir::toNativeSeparators(rootDir.canonicalPath());
        mySettingsPath += QDir::separator() + QLatin1String("settings");
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, mySettingsPath);
    }
#endif

    initQSsh();

    TerminalManager terminalManager;
    TaskManager taskManager;

    // TODO Qt Creator uses a more advanced approach, maybe worth to follow parts of it
    const QString translationsPath = QDir::cleanPath(resourcePath + "/translations");
    QTranslator translator;
    if (translator.load(QLocale(), "qtcreator", "_", translationsPath))
        app.installTranslator(&translator);
    QTranslator qtTranslator;
    if (qtTranslator.load(QLocale(), "qt", "_", translationsPath))
        app.installTranslator(&qtTranslator);

    Configuration configuration;

    Dispatcher dispatcher;
    dispatcher.registerWorkerType<BuiltinWorker>("builtin");
    dispatcher.registerWorkerType<EngineWorker>("engine-command");

    const QDir modulesDir(resourcePath + '/' + MODULES_PATH);
    QFileInfoList modules = modulesDir.entryInfoList({}, QDir::Dirs, QDir::Name);
    modules = Utils::filtered(modules, [](const QFileInfo &module) {
        return QDir(module.filePath()).exists(Constants::MODULE_MANIFEST_FILE);
    });
    if (modules.isEmpty()) {
        qCCritical(sfdk) << "No module found. Check your installation.";
        return SFDK_EXIT_ABNORMAL;
    }
    for (const QFileInfo &module : modules) {
        if (!dispatcher.load(module.filePath()))
            return SFDK_EXIT_ABNORMAL;
    }
    if (Dispatcher::domain(Constants::GENERAL_DOMAIN_NAME) == nullptr) {
        qCCritical(sfdk) << "No module in the" << QLatin1String(Constants::GENERAL_DOMAIN_NAME)
            << "domain. Check your installation.";
        return SFDK_EXIT_ABNORMAL;
    }

    bool showVersion = false;

    CommandLineParser parser(app.arguments());
    switch (parser.result()) {
    case CommandLineParser::BadUsage:
        return SFDK_EXIT_ABNORMAL;

    case CommandLineParser::Dispatch:
        break;

    case CommandLineParser::Usage:
        return EXIT_SUCCESS;

    case CommandLineParser::Version:
        showVersion = true;
    }

    Session session(!parser.noSession());

    if (!parser.useSystemSettingsOnly()) {
        if (!configuration.load())
            return SFDK_EXIT_ABNORMAL;
    }

    SdkManager sdkManager(parser.useSystemSettingsOnly());

    if (!parser.setCurrentWorkingDirectory())
        return SFDK_EXIT_ABNORMAL; // bad usage

    if (!parser.validateCommandScopeConfiguration())
        return SFDK_EXIT_ABNORMAL; // bad usage

    if (showVersion) {
        QString versionFile = SdkManager::installationPath() + '/' + VERSION_FILE_PATH;
        Utils::FileReader reader;
        QString errorString;
        if (!reader.fetch(versionFile, &errorString)) {
            qCCritical(sfdk) << "Error reading version file" << versionFile << ":"
                << qPrintable(errorString);
            return SFDK_EXIT_ABNORMAL;
        }

        qout() << reader.data();
        return EXIT_SUCCESS;
    }

    /*
     * Setting verbosity so late in order to not complicate command line parsing
     * has the following (not so) bad implications:
     *
     * 1) Debug messages originated prior to this point are not enabled when
     *    they should be
     *    - These can be still enabled using other method like exporting
     *      QT_LOGGING_RULES
     *    - This can be actually considered as an advantace - it allows to
     *      divide the debug messages to two groups: initialization related and
     *      command execution related, former of which are less likely to be
     *      needed while debugging usual issues at user side
     *
     * 2) Info messages originated prior to this point are not supressed when
     *    they should be
     *    - There should be no need to issue info messages prior to this point.
     *      Check logging conventions.
     */
    switch (parser.verbosity()) {
    case CommandLineParser::Quiet:
        QLoggingCategory::setFilterRules("sfdk.info=false");
        break;
    case CommandLineParser::Normal:
        /* noop */
        break;
    case CommandLineParser::Debug:
        QLoggingCategory::setFilterRules("sfdk.debug=true");
        SdkManager::setEnableReversePathMapping(false);
        break;
    }

    QTimer::singleShot(0, [&]() {
        const Worker *const worker = parser.command()->module->worker;
        int exitCode;
        switch (worker->run(parser.command(), parser.commandArguments(), &exitCode)) {
        case Worker::NoSuchCommand:
            // The worker is responsible for printing an error message in this case
            app.exit(SFDK_EXIT_ABNORMAL);
            return;

        case Worker::BadUsage:
            parser.commandBriefUsage(qerr(), parser.command());
            app.exit(SFDK_EXIT_ABNORMAL);
            return;

        case Worker::NormalExit:
            if (!parser.useSystemSettingsOnly())
                SdkManager::saveSettings();
            app.exit(exitCode);
            return;
        }

        Q_ASSERT(false);
        app.exit(SFDK_EXIT_ABNORMAL);
    });

    return app.exec();
}
