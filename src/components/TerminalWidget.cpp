#include "TerminalWidget.h"

#include <QPlainTextEdit>
#include <QVBoxLayout>
#include <QKeyEvent>
#include <QDateTime>
#include <QTimer>

#ifdef Q_OS_UNIX
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#endif

#ifdef Q_OS_WIN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

TerminalWidget::TerminalWidget(QWidget *parent)
    : QWidget(parent), m_proc(nullptr)
{
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(2);

    m_output = new QPlainTextEdit(this);
    // Read-only to prevent double-echo. We capture key presses and send them to the shell.
    m_output->setReadOnly(true);
    m_output->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_output->setPlaceholderText("Type commands here. Enter to run. Ctrl+C to interrupt.");
    m_output->setFocusPolicy(Qt::StrongFocus);
    m_output->setCursorWidth(2);
    m_output->setUndoRedoEnabled(false);

    v->addWidget(m_output, 1);

    // intercept keys on the output for direct typing
    m_output->installEventFilter(this);

    m_flushTimer = new QTimer(this);
    m_flushTimer->setSingleShot(true);
    connect(m_flushTimer, &QTimer::timeout, this, &TerminalWidget::flushPendingOutput);

    startShell();
}

TerminalWidget::~TerminalWidget()
{
    if (m_proc)
    {
        m_proc->kill();
        m_proc->waitForFinished(1000);
        delete m_proc;
    }
}

void TerminalWidget::startShell()
{
    if (m_flushTimer && m_flushTimer->isActive()) {
        m_flushTimer->stop();
    }
    m_pendingOutput.clear();

    if (m_proc)
    {
        m_proc->kill();
        m_proc->waitForFinished(200);
        delete m_proc;
        m_proc = nullptr;
    }

    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::MergedChannels);

#ifdef Q_OS_WIN
    // ask windows CreateProcess to put child in its own process group
    m_proc->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args){
        args->flags |= CREATE_NEW_PROCESS_GROUP; // so GenerateConsoleCtrlEvent can target it
    });

    m_proc->start("powershell.exe", QStringList() << "-NoLogo" << "-NoProfile");
#else
    // Use user's shell
    QString shell = qEnvironmentVariable("SHELL", "/bin/bash");
    // For Unix, prefer an interactive shell:
    m_proc->start(shell, QStringList() << "-i");
#endif

    connect(m_proc, &QProcess::readyReadStandardOutput, this, &TerminalWidget::onProcessReadyRead);
    connect(m_proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, &TerminalWidget::onProcessFinished);

    if (!m_proc->waitForStarted(1000))
    {
        appendOutputText("Failed to start shell process.\n");
    }
    else
    {
        appendOutputText(QString("Shell started (pid=%1)\n").arg(m_proc->processId()));
    }
}

void TerminalWidget::onProcessReadyRead()
{
    if (!m_proc) return;

    QByteArray data = m_proc->readAll();

    if (!data.isEmpty()) {
        m_pendingOutput.append(data);
        const int maxPending = 1024 * 1024; // 1 MB buffer to avoid UI stalls
        if (m_pendingOutput.size() > maxPending) {
            m_pendingOutput = m_pendingOutput.right(maxPending);
        }
        if (!m_flushTimer->isActive()) {
            m_flushTimer->start(m_flushIntervalMs);
        }
    }
}

void TerminalWidget::flushPendingOutput()
{
    if (m_pendingOutput.isEmpty()) return;

    const int chunkSize = 32 * 1024;
    QByteArray chunk = m_pendingOutput.left(chunkSize);
    m_pendingOutput.remove(0, chunk.size());

    appendOutputText(QString::fromLocal8Bit(chunk));

    if (!m_pendingOutput.isEmpty()) {
        m_flushTimer->start(m_flushIntervalMs);
    }
}

void TerminalWidget::onProcessFinished(int exitCode, QProcess::ExitStatus status)
{
    Q_UNUSED(status)
    appendOutputText(QString("\nProcess finished with code %1\n").arg(exitCode));

    if (m_restartShellOnExit) {
        m_restartShellOnExit = false;
        startShell();
    }
}

void TerminalWidget::writeToProcess(const QByteArray &data)
{
    if (!m_proc) return;
    m_proc->write(data);
}

void TerminalWidget::onInterrupt()
{
    sendCtrlCToProcess();
}

void TerminalWidget::sendCtrlCToProcess()
{
    if (!m_proc) return;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const bool hardKill = (m_lastInterruptMs != 0 && (nowMs - m_lastInterruptMs) < 800);
    m_lastInterruptMs = nowMs;
    if (hardKill) {
        hardKillProcessTree();
        return;
    }

    // Best-effort: send ETX on stdin (works for some console apps even without a real TTY).
    writeToProcess("\x03");

#ifdef Q_OS_UNIX
    qint64 pid = m_proc->processId();
    if (pid > 0)
    {
        // Send SIGINT to the whole process group (best effort).
        // If the child process is not the group leader, this might not affect grandchildren.
        ::kill(-static_cast<pid_t>(pid), SIGINT); // negative = process group
        appendOutputText("\n[Sent SIGINT to process group]\n");
    }
#else
    // Windows: try GenerateConsoleCtrlEvent to send CTRL_C to the child process group.
    DWORD pid = static_cast<DWORD>(m_proc->processId());
    if (pid == 0) {
        m_proc->kill();
        return;
    }

    // Attach to the child console, send event, then detach.
    // NOTE: AttachConsole only succeeds if the child has a console. Using CREATE_NEW_PROCESS_GROUP
    // on creation increases chances this will work. This is a best-effort approach.
    BOOL attached = AttachConsole(pid);
    if (attached) {
        // Disable Ctrl-C handling in this process so we don't kill ourselves.
        SetConsoleCtrlHandler(NULL, TRUE);
        GenerateConsoleCtrlEvent(CTRL_C_EVENT, pid); // use pid as process group id
        GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid); // stronger interrupt for stubborn loops
        // Let the child handle it
        Sleep(200);
        SetConsoleCtrlHandler(NULL, FALSE);
        FreeConsole();
        appendOutputText("\n[Sent CTRL+C to process (best-effort)]\n");
    } else {
        // fallback: hard kill the process tree
        hardKillProcessTree();
    }
#endif
}

int TerminalWidget::docEndPos() const
{
    QTextCursor c(m_output->document());
    c.movePosition(QTextCursor::End);
    return c.position();
}

QString TerminalWidget::currentInputText() const
{
    QTextCursor c(m_output->document());
    c.setPosition(m_inputStartPos);
    c.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    QString text = c.selectedText();
    text.replace(QChar(0x2029), '\n');
    return text;
}

void TerminalWidget::replaceCurrentInput(const QString &text)
{
    QTextCursor c(m_output->document());
    c.setPosition(m_inputStartPos);
    c.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    c.insertText(text);
    m_output->setTextCursor(c);
}

void TerminalWidget::appendOutputText(const QString &text)
{
    if (text.isEmpty()) return;

    const QString input = currentInputText();

    QTextCursor currentCursor = m_output->textCursor();
    int cursorOffset = currentCursor.position() - m_inputStartPos;
    if (cursorOffset < 0) cursorOffset = 0;
    if (cursorOffset > input.size()) cursorOffset = input.size();

    // Remove the current input from the end, append output, then re-insert input.
    QTextCursor c(m_output->document());
    c.setPosition(m_inputStartPos);
    c.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    c.removeSelectedText();

    c.movePosition(QTextCursor::End);
    c.insertText(text);

    m_inputStartPos = c.position();

    if (!input.isEmpty()) {
        c.insertText(input);
    }

    trimOutputIfNeeded();

    QTextCursor newCursor(m_output->document());
    int endPos = docEndPos();
    int targetPos = m_inputStartPos + cursorOffset;
    if (targetPos > endPos) targetPos = endPos;
    newCursor.setPosition(targetPos);
    m_output->setTextCursor(newCursor);
    m_output->ensureCursorVisible();
}

void TerminalWidget::trimOutputIfNeeded()
{
    int docChars = m_output->document()->characterCount();
    if (docChars <= m_maxOutputChars) {
        return;
    }

    int removeCount = docChars - m_maxOutputChars;
    if (removeCount > m_inputStartPos) {
        removeCount = m_inputStartPos;
    }
    if (removeCount <= 0) {
        return;
    }

    QTextCursor c(m_output->document());
    c.movePosition(QTextCursor::Start);
    c.movePosition(QTextCursor::Right, QTextCursor::KeepAnchor, removeCount);
    c.removeSelectedText();
    m_inputStartPos -= removeCount;
    if (m_inputStartPos < 0) m_inputStartPos = 0;
}

void TerminalWidget::hardKillProcessTree()
{
#ifdef Q_OS_WIN
    if (!m_proc) return;
    DWORD pid = static_cast<DWORD>(m_proc->processId());
    if (pid == 0) return;

    m_restartShellOnExit = true;
    QProcess::startDetached("taskkill", QStringList() << "/T" << "/F" << "/PID" << QString::number(pid));
    QTimer::singleShot(500, this, [this](){
        if (m_proc && m_proc->state() == QProcess::Running) {
            m_proc->kill();
        }
    });
    appendOutputText("\n[Hard stop: killed process tree]\n");
#else
    if (m_proc) {
        m_proc->terminate();
        QTimer::singleShot(500, this, [this](){
            if (m_proc && m_proc->state() == QProcess::Running) {
                m_proc->kill();
            }
        });
        appendOutputText("\n[Hard stop: terminated process]\n");
    }
#endif
}

void TerminalWidget::setFocusToInput()
{
    QTextCursor c(m_output->document());
    c.movePosition(QTextCursor::End);
    m_output->setTextCursor(c);
    m_output->setFocus();
}

// Event filter for history handling
bool TerminalWidget::eventFilter(QObject *obj, QEvent *ev)
{
    if (obj == m_output && ev->type() == QEvent::KeyPress) {
        QKeyEvent* ke = static_cast<QKeyEvent*>(ev);

        // Ctrl+C: interrupt
        if (ke->key() == Qt::Key_C && (ke->modifiers() & Qt::ControlModifier)) {
            sendCtrlCToProcess();
            replaceCurrentInput("");
            return true;
        }

        // Enter: commit command
        if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
            QString cmd = currentInputText();
            if (!cmd.isEmpty()) {
                m_history.push_back(cmd);
                m_historyIndex = static_cast<int>(m_history.size());
            }

            // finalize the line in the UI
            QTextCursor c(m_output->document());
            c.movePosition(QTextCursor::End);
            c.insertText("\n");
            m_output->setTextCursor(c);
            m_inputStartPos = c.position();

            // send to process
            if (m_proc) {
                QByteArray bytes = cmd.toLocal8Bit();
                bytes.append('\n');
                writeToProcess(bytes);
            }
            return true;
        }

        // History (Up/Down)
        if (ke->key() == Qt::Key_Up) {
            if (!m_history.empty()) {
                if (m_historyIndex < 0) {
                    m_historyIndex = static_cast<int>(m_history.size());
                }
                if (m_historyIndex > 0) {
                    --m_historyIndex;
                }
                if (m_historyIndex >= 0 && m_historyIndex < static_cast<int>(m_history.size())) {
                    replaceCurrentInput(m_history[m_historyIndex]);
                }
            }
            return true;
        }
        if (ke->key() == Qt::Key_Down) {
            if (!m_history.empty()) {
                if (m_historyIndex < static_cast<int>(m_history.size()) - 1) {
                    ++m_historyIndex;
                    replaceCurrentInput(m_history[m_historyIndex]);
                } else {
                    m_historyIndex = static_cast<int>(m_history.size());
                    replaceCurrentInput("");
                }
            }
            return true;
        }

        // Normalize cursor to input area
        QTextCursor c = m_output->textCursor();
        if (c.hasSelection() && c.selectionStart() < m_inputStartPos) {
            c.clearSelection();
            c.setPosition(docEndPos());
            m_output->setTextCursor(c);
        }
        if (c.position() < m_inputStartPos) {
            c.setPosition(m_inputStartPos);
            m_output->setTextCursor(c);
        }

        const int endPos = docEndPos();
        const int inputEndPos = endPos;

        // Navigation within the current input
        if (ke->key() == Qt::Key_Left) {
            if (c.position() > m_inputStartPos) {
                c.setPosition(c.position() - 1);
                m_output->setTextCursor(c);
            }
            return true;
        }
        if (ke->key() == Qt::Key_Right) {
            if (c.position() < inputEndPos) {
                c.setPosition(c.position() + 1);
                m_output->setTextCursor(c);
            }
            return true;
        }
        if (ke->key() == Qt::Key_Home) {
            c.setPosition(m_inputStartPos);
            m_output->setTextCursor(c);
            return true;
        }
        if (ke->key() == Qt::Key_End) {
            c.setPosition(inputEndPos);
            m_output->setTextCursor(c);
            return true;
        }

        // Backspace/Delete inside input
        if (ke->key() == Qt::Key_Backspace) {
            if (c.hasSelection()) {
                if (c.selectionStart() >= m_inputStartPos) {
                    c.removeSelectedText();
                    m_output->setTextCursor(c);
                    m_historyIndex = static_cast<int>(m_history.size());
                }
            } else if (c.position() > m_inputStartPos) {
                c.deletePreviousChar();
                m_output->setTextCursor(c);
                m_historyIndex = static_cast<int>(m_history.size());
            }
            return true;
        }
        if (ke->key() == Qt::Key_Delete) {
            if (c.hasSelection()) {
                if (c.selectionStart() >= m_inputStartPos) {
                    c.removeSelectedText();
                    m_output->setTextCursor(c);
                    m_historyIndex = static_cast<int>(m_history.size());
                }
            } else if (c.position() < inputEndPos) {
                c.deleteChar();
                m_output->setTextCursor(c);
                m_historyIndex = static_cast<int>(m_history.size());
            }
            return true;
        }

        // Printable characters
        QString text = ke->text();
        if (!text.isEmpty() && !(ke->modifiers() & Qt::ControlModifier)) {
            if (c.position() < m_inputStartPos) {
                c.setPosition(m_inputStartPos);
            }
            c.insertText(text);
            m_output->setTextCursor(c);
            m_historyIndex = static_cast<int>(m_history.size());
            return true;
        }
    }

    return QWidget::eventFilter(obj, ev);
}
