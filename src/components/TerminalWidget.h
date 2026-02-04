#pragma once
#include <QWidget>
#include <QProcess>

#include <vector>
#include <memory>

class QPlainTextEdit;
class QProcess;
class QTimer;

class TerminalWidget : public QWidget
{
    Q_OBJECT
public:
    explicit TerminalWidget(QWidget *parent = nullptr);
    ~TerminalWidget();
    void setFocusToInput();

private slots:
    void onProcessReadyRead();
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);
    void onInterrupt();
    void flushPendingOutput();

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;

private:
    void startShell();
    void writeToProcess(const QByteArray &data);
    void sendCtrlCToProcess();
    void appendOutputText(const QString &text);
    void trimOutputIfNeeded();
    QString currentInputText() const;
    void replaceCurrentInput(const QString &text);
    int docEndPos() const;
    void hardKillProcessTree();

    QPlainTextEdit *m_output;
    QProcess *m_proc;
    QTimer *m_flushTimer;
    QByteArray m_pendingOutput;
    int m_inputStartPos = 0;
    bool m_restartShellOnExit = false;
    qint64 m_lastInterruptMs = 0;
    const int m_flushIntervalMs = 16;

    std::vector<QString> m_history;
    int m_historyIndex = -1;

    // limit output (avoid memory explosion)
    const int m_maxOutputChars = 200000; // adjust as needed
};
