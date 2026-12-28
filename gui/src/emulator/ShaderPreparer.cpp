#include "ShaderPreparer.hpp"

#include <QProcessEnvironment>

#include "EmulatorLauncher.hpp"
#include "LaunchEnvironment.hpp"
#include "TitleScanner.hpp"

namespace {
    // The core's settings come from the application, never from the environment it was started in,
    // but for the switch that games are launched with too.
    QProcessEnvironment coreEnvironment()
    {
        auto environment = QProcessEnvironment::systemEnvironment();
        const bool metal4 = metal4Pipelines(environment);
        for (const auto &key: environment.keys())
            if (key.startsWith("WEMU_"))
                environment.remove(key);
        if (metal4)
            environment.insert("WEMU_METAL4_PIPELINES", "1");
        return environment;
    }
} // namespace

ShaderPreparer::ShaderPreparer(TitleScanner &library, EmulatorLauncher &game, QObject *parent) :
    QObject(parent), m_library(library), m_game(game)
{
    m_refresh.setSingleShot(true);
    m_refresh.setInterval(300);
    connect(&m_refresh, &QTimer::timeout, this, &ShaderPreparer::askStates);
    // Pipelines being compiled when it is told to stop are finished first; a stuck driver is not waited for.
    m_kill.setSingleShot(true);
    m_kill.setInterval(15000);
    connect(&m_kill, &QTimer::timeout, &m_process, &QProcess::kill);

    for (auto *process: {&m_process, &m_query}) {
        process->setProcessEnvironment(coreEnvironment());
        process->setStandardErrorFile(QProcess::nullDevice());
        EmulatorLauncher::lowerPriority(*process);
    }
    connect(&m_process, &QProcess::readyReadStandardOutput, this, &ShaderPreparer::readProgress);
    connect(&m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        readProgress();
        // A crash of the graphics driver only loses what was being compiled: go on, as long as each
        // try gets further than the last one.
        if (status != QProcess::NormalExit && !m_stopping && m_done > m_crashedAt) {
            m_crashedAt = m_done;
            m_done = m_total = 0;
            touch();
            return m_process.start();
        }
        ended(!m_stopping && (code || status != QProcess::NormalExit));
    });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            ended(true);
    });
    connect(&m_query, &QProcess::finished, this, [this] {
        for (const auto &game: std::as_const(m_asked)) {
            auto state = parseState(m_query.readLine());
            if (state.kind.isEmpty())
                break;
            state.error = m_states.value(game).error;
            m_states.insert(game, state);
        }
        m_query.readAll();
        touch();
    });

    connect(&m_library, &QAbstractItemModel::modelReset, this, &ShaderPreparer::refresh);
    connect(&m_library, &QAbstractItemModel::rowsInserted, this, &ShaderPreparer::refresh);
    // A session notes the shaders it meets, and has the machine to itself.
    connect(&m_game, &EmulatorLauncher::stateChanged, this, [this](bool running) {
        if (running)
            stop();
        else
            refresh();
    });
    refresh();
}

ShaderPreparer::~ShaderPreparer()
{
    for (auto *process: {&m_process, &m_query}) {
        process->disconnect(this);
        if (process->state() == QProcess::NotRunning)
            continue;
        process->terminate();
        if (!process->waitForFinished(5000)) {
            process->kill();
            process->waitForFinished();
        }
    }
}

ShaderPreparer::State ShaderPreparer::parseState(const QByteArray &line)
{
    const auto words = line.simplified().split(' ');
    if (words.size() < 4 || !QList<QByteArray>{"never", "partial", "ready", "outdated"}.contains(words[0]))
        return {};
    State state{QString::fromLatin1(words[0])};
    bool known{}, prepared{}, failed{};
    state.known = words[1].toInt(&known);
    state.prepared = words[2].toInt(&prepared);
    state.failed = words[3].toInt(&failed);
    return known && prepared && failed ? state : State{};
}

bool ShaderPreparer::parseProgress(const QByteArray &line, int &done, int &total)
{
    const auto words = line.simplified().split(' ');
    if (words.size() != 3 || words[0] != "progress")
        return false;
    bool first{}, second{};
    const int a = words[1].toInt(&first), b = words[2].toInt(&second);
    if (!first || !second || a < 0 || b < a)
        return false;
    done = a;
    total = b;
    return true;
}

QVariantMap ShaderPreparer::state(const QString &rpxPath) const
{
    const auto state = m_states.value(rpxPath);
    return {{"kind", state.kind}, {"known", state.known}, {"prepared", state.prepared}, {"failed", state.failed}, {"error", state.error}};
}

void ShaderPreparer::start(const QString &rpxPath)
{
    if (running() || m_game.running() || m_states.value(rpxPath).kind.isEmpty())
        return;
    const auto core = EmulatorLauncher::coreBinary();
    m_states[rpxPath].error = core.isEmpty();
    if (core.isEmpty())
        return touch();
    m_current = rpxPath;
    m_done = 0;
    m_total = 0;
    m_crashedAt = 0;
    m_stopping = false;
    touch();
    emit runningChanged(true);
    // An update only holds the files it changes: the others are in the base game's folder.
    auto environment = coreEnvironment();
    for (int row = 0; row < m_library.rowCount({}); ++row)
        if (const auto index = m_library.index(row); m_library.data(index, TitleScanner::RpxPathRole).toString() == rpxPath)
            environment.insert("WEMU_CONTENT_LAYER", m_library.data(index, TitleScanner::ContentPathRole).toString());
    m_process.setProcessEnvironment(environment);
    m_process.start(core, {"--prepare-shaders", rpxPath});
}

void ShaderPreparer::stop()
{
    if (!running() || m_stopping)
        return;
    m_stopping = true;
    m_process.terminate();
    m_kill.start();
    touch();
}

void ShaderPreparer::refresh() { m_refresh.start(); }

void ShaderPreparer::askStates()
{
    if (m_query.state() != QProcess::NotRunning)
        return m_refresh.start();
    m_asked.clear();
    for (int row = 0; row < m_library.rowCount({}); ++row)
        m_asked.append(m_library.data(m_library.index(row), TitleScanner::RpxPathRole).toString());
    const auto core = EmulatorLauncher::coreBinary();
    if (!m_asked.isEmpty() && !core.isEmpty())
        m_query.start(core, QStringList{"--shader-states"} + m_asked);
}

void ShaderPreparer::readProgress()
{
    bool read = false;
    while (m_process.canReadLine())
        read |= parseProgress(m_process.readLine(), m_done, m_total);
    if (read)
        touch();
}

void ShaderPreparer::ended(bool failed)
{
    if (!running())
        return;
    m_kill.stop();
    m_states[m_current].error = failed;
    m_current.clear();
    m_stopping = false;
    touch();
    emit runningChanged(false);
    refresh();
}

void ShaderPreparer::touch()
{
    ++m_revision;
    emit changed();
}
