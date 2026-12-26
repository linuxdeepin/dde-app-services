// SPDX-FileCopyrightText: 2021 - 2022 Uniontech Software Technology Co.,Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDebug>
#include <DLog>

#include "dconfigserver.h"

#include <csignal>
#include <QSocketNotifier>
#include <QScopeGuard>
#include <sys/signalfd.h>
#include <unistd.h>

int main(int argc, char *argv[])
{
    // Block before Qt starts worker threads. Only the event loop may run
    // shutdown handlers and flush the remaining configuration caches.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, nullptr) != 0) {
        qErrnoWarning("Cannot block termination signals");
        return 1;
    }
    const int fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd < 0) {
        qErrnoWarning("Cannot create signal descriptor");
        return 1;
    }
    const auto closeFd = qScopeGuard([fd] { close(fd); });

    QCoreApplication a(argc, argv);
    QSocketNotifier notifier(fd, QSocketNotifier::Read);
    QObject::connect(&notifier, &QSocketNotifier::activated, &a, [fd] {
        signalfd_siginfo info;
        if (read(fd, &info, sizeof(info)) == sizeof(info))
            QCoreApplication::quit();
    });
    a.setOrganizationName("deepin");
    a.setApplicationName("dde-dconfig-daemon");

    QCommandLineParser parser;
    parser.addHelpOption();

    QCommandLineOption delayTimeOption("t", QCoreApplication::translate("main", "delay time when need to release resource."), "time", QString::number(0));
    parser.addOption(delayTimeOption);

    QCommandLineOption localPrefixOption("p", QCoreApplication::translate("main", "working prefix directory."), "prefix", QString());
    parser.addOption(localPrefixOption);

    QCommandLineOption exitOption("e", QCoreApplication::translate("main", "exit application when all resource released."), "exit", QString::number(true));
    parser.addOption(exitOption);

    parser.process(a);

    DSGConfigServer dsgConfig;

    if (parser.isSet(delayTimeOption)) {
        dsgConfig.setDelayReleaseTime(parser.value(delayTimeOption).toInt());
    }

    if (parser.isSet(localPrefixOption)) {
        dsgConfig.setLocalPrefix(parser.value(localPrefixOption));
    }

    if (parser.isSet(exitOption)) {
        dsgConfig.setEnableExit(QVariant(parser.value(exitOption)).toBool());
    }

    if (dsgConfig.registerService()) {
        qInfo() << "Starting dconfig daemon succeeded.";
    } else {
        qInfo() << "Starting dconfig daemon failed.";
        return 1;
    }

    // Initialization of DtkCore needs to be later than `registerService` avoid earlier request itself.
    Dtk::Core::DLogManager::registerConsoleAppender();
    const char *logsDirectory("LOGS_DIRECTORY");
    if (!qEnvironmentVariableIsEmpty(logsDirectory)) {
        const QString path(qEnvironmentVariable(logsDirectory));
        const auto logPath(QString("%1/%2/%2.log").arg(path).arg(a.applicationName()));
        const QFileInfo file(logPath);
        if (!file.exists()) {
            if (!QDir().mkpath(file.absoluteDir().path())) {
                qWarning() << "Failed to create log path." << file.absoluteFilePath();
            }
        }
        Dtk::Core::DLogManager::setlogFilePath(logPath);
    }
    Dtk::Core::DLogManager::registerFileAppender();
    qInfo() << "Log path is:" << Dtk::Core::DLogManager::getlogFilePath();
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, [&dsgConfig]() {
        qInfo() << "Exit dconfig daemon and release resources.";
        dsgConfig.exit();
    });

    dsgConfig.initialize(); // Initialize dconfig daemon

    return a.exec();
}
