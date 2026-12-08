/*
 *  SPDX-FileCopyrightText: 2021 Felipe Kinoshita <kinofhek@gmail.com>
 *  SPDX-FileCopyrightText: 2022 Nate Graham <nate@kde.org>
 *  SPDX-FileCopyrightText: 2024 Oliver Beard <olib141@outlook.com>
 *  SPDX-FileCopyrightText: 2025 Robert French <frenchrobertm@outlook.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include <QApplication>
#include <QClipboard>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QProcess>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>

#include <KLocalizedString>

#include "console.h"
#include "k_config.h"
#include "system_update.h"
#include "update_output.h"
#include "update_steps_model.h"
#include "utils.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QtDebug>
#include <memory>
#include <qcontainerfwd.h>
#include <qfuture.h>
#include <qjsondocument.h>
#include <qjsvalue.h>
#include <qlogging.h>
#include <qnumeric.h>
#include <qobject.h>
#include <qprocess.h>
#include <qstringview.h>

using namespace Qt::Literals::StringLiterals;

SystemUpdateBackend::SystemUpdateBackend(QObject *parent)
    : QObject(parent)
{
    m_console = new Console::Model(this);
    m_updateStepsModel = new UpdateStepsNS::Model(this);
}

void SystemUpdateBackend::runUpdate(QJSValue callback = QJSValue(), QJSValue messageCallback = QJSValue())
{
    if (m_console->processRunning || !appState.allowCommands() || blockUpdate())
        return;

    m_updateStepsModel->clearData();

    struct RunResult {
        bool moduleFailed = false;
        QStringList diagnostics;
    };
    const auto result = std::make_shared<RunResult>();

    const auto conclude = [=, this](bool failed) {
        m_updateStepsModel->setAllRunningExitStatus(failed ? UpdateStepsNS::ExitStatus::ERROR : UpdateStepsNS::ExitStatus::SUCCESS);
        callback.call({failed ? 1 : 0});
        appState.setUpdateRunning(false);
        appState.setCommandSucceeded(!failed);

        if (failed) {
            result->diagnostics.removeDuplicates();
            for (const auto &diagnostic : result->diagnostics) {
                m_console->newLine(diagnostic, Console::LogLevel::Error);
                messageCallback.call({diagnostic});
            }
        }
    };

    auto onFinish = [=, this](int exit_code) {
        const bool failed = exit_code != 0 || result->moduleFailed;
        conclude(failed);
        if (failed) {
            qWarning() << "Update failed with exit code " << exit_code;
            m_console->newLine(u"The update has failed. Read the above output for more details."_s, Console::LogLevel::Error);
        }
    };

    auto onError = [=](QProcess::ProcessError error) {
        qWarning() << "Update errored with ProcessError " << error;
        conclude(true);
    };

    auto parser = [=, this](QString line, Console::LogLevel lvl) {
        if (line.isEmpty())
            return;

        if (!line.startsWith(u'{')) {
            auto out = formatForConsole(line);
            if (!out.trimmed().isEmpty())
                m_console->newLine(out.trimmed(), lvl);
            return;
        }

        auto json = QJsonDocument::fromJson(line.toUtf8()).object();

        if (!(json.contains(u"level"_s) && json.contains(u"msg"_s) && json.contains(u"module"_s)))
            return;

        QString level = json.value(u"level"_s).toString();
        QString msg = json.value(u"msg"_s).toString();
        QString module = json.value(u"module"_s).toString();
        QString output = json.value(u"output"_s).toString();

        // Parse the exit code
        UpdateStepsNS::ExitStatus status = UpdateStepsNS::ExitStatus::NO_CHANGE;
        if (const QJsonValue exitVal = json.value(u"exit_code"_s); exitVal.isDouble())
            status = exitVal.toInt() == 0 ? UpdateStepsNS::ExitStatus::SUCCESS : UpdateStepsNS::ExitStatus::ERROR;

        if (msg == u"module_fail"_s)
            status = UpdateStepsNS::ExitStatus::ERROR;
        if (status == UpdateStepsNS::ExitStatus::ERROR)
            result->moduleFailed = true;

        if (module == u"system"_s) {
            const QString cleanOutput = formatForConsole(output);
            if (cleanOutput.contains(u"Insufficient free space"_s) || cleanOutput.contains(u"min-free-space-percent"_s))
                result->diagnostics.append(i18n("There is not enough free space available for system updates."));
            for (const auto &packages : UpdateOutput::missingLayeredPackages(cleanOutput))
                result->diagnostics.append(i18n("These layered packages were unavailable during the system update: %1", packages));
            if (status == UpdateStepsNS::ExitStatus::SUCCESS)
                result->diagnostics.clear();
        }

        const auto parsed = UpdateOutput::parse(module, output, msg);
        m_updateStepsModel->updateData(module,
                                      parsed.progress ? parsed.progress->current : UpdateStepsNS::ProgressNoChange,
                                      parsed.progress ? parsed.progress->total : UpdateStepsNS::ProgressNoChange,
                                      status);

        using namespace Console;
        LogLevel log_level = LogLevel::Warn;

        if (level == u"INFO"_s)
            log_level = LogLevel::Info;
        else if (level == u"DEBUG"_s)
            log_level = LogLevel::Debug;
        else if (level == u"WARN"_s)
            log_level = LogLevel::Warn;
        else if (level == u"ERROR"_s)
            log_level = LogLevel::Error;

        if (msg == u"Command output"_s)
            log_level = LogLevel::Debug;

        // don't send output from module_fail, the output is the entire output of the command (very large)
        if (msg == u"module_fail"_s)
            return;

        auto out = formatForConsole(parsed.consoleText);
        if (!out.trimmed().isEmpty())
            m_console->newLine(out, log_level);
    };

    appState.setUpdateRunning(true);
    m_console->runProcess(configIni.getValue(u"Commands"_s, u"systemUpdateCommand"_s).split(u' '), onFinish, onError, parser);
}

void SystemUpdateBackend::setBlockUpdate(bool updateError)
{
    m_blockUpdate = updateError;
    Q_EMIT blockUpdateChanged();
}

QString formatForConsole(const QByteArray &bytes)
{
    return formatForConsole(QString::fromUtf8(bytes));
}

QString formatForConsole(QString line)
{
    // TODO: lots of this is uupd-specific, but shouldn't break other update commands

    { // Do not send specific unhelpful lines that get spammed a lot
        const QStringList list = {u"Updating"_s, u"scanned progress"_s};

        for (const auto &spam : list) {
            if (line.trimmed() == spam)
                return u""_s;
        }
    }

    { // Remove ANSI escape patterns
        static QRegularExpression ansiEscapePattern(QStringLiteral(R"(\x1b\[[0-9;]*m)"));
        line.replace(ansiEscapePattern, u""_s);
    }

    return line;
}

#include "moc_system_update.cpp"
