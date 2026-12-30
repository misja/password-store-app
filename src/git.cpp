#include "git.h"
#include "jscallback.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVector>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace {

const char *AskPassMarker = "PASSWORD_STORE_ASKPASS";
const char *SshMarker = "PASSWORD_STORE_SSH";
// ssh options, one argument per line
const char *SshOptionsVariable = "PASSWORD_STORE_SSH_OPTIONS";
const char *UsernameVariable = "PASSWORD_STORE_GIT_USERNAME";
const char *PasswordVariable = "PASSWORD_STORE_GIT_PASSWORD";
// Credentials are only given to prompts that name this host
const char *HostVariable = "PASSWORD_STORE_GIT_HOST";

// The last few lines of output say what went wrong. Hints are about commands
// the user doesn't see, and what git or ssh goes to is no error.
QString errorText(const QString &output)
{
    QStringList lines;
    for (const QString &line : output.split(QLatin1Char('\n'), QString::SkipEmptyParts)) {
        if (!line.startsWith(QLatin1String("hint:")) && !line.startsWith(QLatin1String("Cloning into "))
                && !line.startsWith(QLatin1String("To "))
                && !line.startsWith(QLatin1String("Warning: Permanently added")))
            lines << line;
    }
    while (lines.size() > 4)
        lines.removeFirst();
    const QString text = lines.join(QLatin1Char('\n')).trimmed();
    return text.isEmpty() ? Git::tr("git stopped without saying why") : text;
}

// A commit needs an author, a rebase or merge a committer
bool isAuthorMissing(const QString &output)
{
    return output.contains(QLatin1String("Author identity unknown"))
            || output.contains(QLatin1String("Committer identity unknown"));
}

// Entries that conflict between two sides, without .gpg
struct Conflicts
{
    QStringList changed; // On both sides
    QStringList deleted; // On one side, and changed on the other
};

// Reads the output of git merge-tree -z, false if anything but regular
// files of entries conflicts
bool parseConflicts(const QString &output, Conflicts *conflicts)
{
    const QRegularExpression entry(QStringLiteral("^100(?:644|755) [0-9a-f]+ ([123])\t(.+)\\.gpg$"),
                                   QRegularExpression::DotMatchesEverythingOption);
    QMap<QString, QString> stages;
    // The first record is the merged tree
    for (const QString &record : output.split(QChar(0), QString::SkipEmptyParts).mid(1)) {
        const QRegularExpressionMatch match = entry.match(record);
        if (!match.hasMatch() || match.captured(2).contains(QChar(QChar::ReplacementCharacter)))
            return false;
        stages[match.captured(2)] += match.captured(1);
    }
    for (auto it = stages.constBegin(); it != stages.constEnd(); ++it) {
        // 1 is the common version, 2 is ours and 3 is theirs
        if (it.value().endsWith(QLatin1String("23")))
            conflicts->changed << it.key();
        else
            conflicts->deleted << it.key();
    }
    return !stages.isEmpty();
}

// Exists while an operation changes the store
const QString Marker = QStringLiteral("/.git/password-store-app");

bool isRepository(const QString &path)
{
    return !path.isEmpty() && QFileInfo(path + QStringLiteral("/.git")).exists();
}

// Host of an URL or of scp-like [user@]host:path
QString hostOf(const QString &url)
{
    if (url.contains(QLatin1String("://")))
        return QUrl(url).host();
    const QString hostPart = url.section(QLatin1Char(':'), 0, 0);
    return hostPart.mid(hostPart.lastIndexOf(QLatin1Char('@')) + 1);
}

}

OperationQueue::OperationQueue(QObject *parent)
    : QObject(parent)
    , m_running(false)
{
}

void OperationQueue::add(const Item &item)
{
    m_items.enqueue(item);
    if (!m_running)
        runNext();
}

void OperationQueue::runNext()
{
    const bool wasRunning = m_running;
    m_running = !m_items.isEmpty();
    if (m_running != wasRunning)
        emit runningChanged();
    if (m_running) {
        // Later, so a long queue doesn't grow the stack
        m_items.dequeue()([this]() { QTimer::singleShot(0, this, &OperationQueue::runNext); });
    }
}

Git::Git(const QString &dataDir, QObject *parent)
    : QObject(parent)
    , m_program(QStandardPaths::findExecutable(QStringLiteral("git")))
    , m_dataDir(dataDir)
    , m_authMode(QStringLiteral("ssh-key"))
    , m_authorKnown(true)
    , m_authorChecks(0)
    , m_rebaseOnPull(true)
    , m_hasUnsynced(false)
    , m_syncWaiting(false)
    , m_finishing(false)
    , m_networkProcess(nullptr)
{
    connect(&m_local, &OperationQueue::runningChanged, this, &Git::busyChanged);
    connect(&m_network, &OperationQueue::runningChanged, this, &Git::syncingChanged);
    connect(this, &Git::remoteUrlChanged, this, &Git::unsyncedChanged);
    QDir().mkpath(m_dataDir + QStringLiteral("/ssh"));
}

int Git::runHelper(int argc, char *argv[])
{
    // git runs GIT_SSH with at least the host and a command, askpass gets
    // only the prompt
    if (qgetenv(SshMarker) == "1" && argc >= 3) {
        const QList<QByteArray> options = qgetenv(SshOptionsVariable).split('\n');
        QVector<char *> args;
        args << const_cast<char *>("ssh");
        for (const QByteArray &option : options)
            args << const_cast<char *>(option.constData());
        for (int i = 1; i < argc; ++i)
            args << argv[i];
        args << nullptr;
        // ssh may run this binary again, as askpass
        unsetenv(SshMarker);
        execvp("ssh", args.data());
        fprintf(stderr, "Could not run ssh: %s\n", strerror(errno));
        return 1;
    }
    if (qgetenv(AskPassMarker) == "1") {
        const QByteArray prompt = argc > 1 ? QByteArray(argv[1]) : QByteArray();
        const QByteArray host = qgetenv(HostVariable);
        // Not for another host, like one an https redirect leads to
        if (host.isEmpty() || !prompt.contains(host))
            return 1;
        QByteArray answer;
        if (prompt.startsWith("Username for '"))
            answer = qgetenv(UsernameVariable);
        else if (prompt.contains("assword"))
            answer = qgetenv(PasswordVariable);
        else
            return 1;
        fprintf(stdout, "%s\n", answer.constData());
        return 0;
    }
    return -1;
}

void Git::setStorePath(const QString &path)
{
    if (path == m_storePath)
        return;
    m_storePath = path;
    m_hasUnsynced = false;
    emit unsyncedChanged();
    emit storePathChanged();
    emit isRepoChanged();
    enqueue([this, path](const Callback &done) {
        m_workPath = path;
        repair([this, done](const QVariantMap &repaired) {
            refreshUnsynced(m_workPath, [done, repaired]() { done(repaired); });
        });
    }, Callback());
    refreshRemoteUrl();
    refreshAuthorKnown();
}

bool Git::isRepo() const
{
    return isRepository(m_storePath);
}

void Git::setAuthMode(const QString &mode)
{
    if (mode == m_authMode)
        return;
    m_authMode = mode;
    emit settingsChanged();
    emit needsPasswordChanged();
}

void Git::setUsername(const QString &username)
{
    if (username == m_username)
        return;
    m_username = username;
    emit settingsChanged();
}

void Git::setAuthorName(const QString &name)
{
    if (name == m_authorName)
        return;
    m_authorName = name;
    emit settingsChanged();
    refreshAuthorKnown();
}

void Git::setAuthorEmail(const QString &email)
{
    if (email == m_authorEmail)
        return;
    m_authorEmail = email;
    emit settingsChanged();
    refreshAuthorKnown();
}

void Git::setRebaseOnPull(bool rebase)
{
    if (rebase == m_rebaseOnPull)
        return;
    m_rebaseOnPull = rebase;
    emit settingsChanged();
}

bool Git::needsPassword() const
{
    return m_authMode == QLatin1String("password") && m_password.isEmpty();
}

void Git::setPassword(const QString &password)
{
    m_password = password;
    emit needsPasswordChanged();
}

void Git::forgetPassword()
{
    m_password.fill(QLatin1Char('\0'));
    m_password.clear();
    emit needsPasswordChanged();
}

QString Git::sshKeyPath() const
{
    return m_dataDir + QStringLiteral("/ssh/id_ed25519");
}

bool Git::hasSshKey() const
{
    return QFile::exists(sshKeyPath());
}

QString Git::publicSshKey() const
{
    QFile file(sshKeyPath() + QStringLiteral(".pub"));
    if (!file.open(QIODevice::ReadOnly))
        return QString();
    return QString::fromUtf8(file.readAll()).trimmed();
}

QString Git::remoteUrlDisplay() const
{
    if (!m_remoteUrl.contains(QLatin1String("://")))
        return m_remoteUrl;
    return QUrl(m_remoteUrl).toDisplayString(QUrl::RemovePassword);
}

QString Git::remoteHost() const
{
    return hostOf(m_remoteUrl);
}

QProcessEnvironment Git::environment(const QString &remoteHost) const
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QString self = QCoreApplication::applicationFilePath();
    const QString sshDir = m_dataDir + QStringLiteral("/ssh");
    QStringList ssh;
    ssh << QStringLiteral("-F") << QStringLiteral("/dev/null")
        // A connection can go silent without being closed. The first covers
        // connecting, the others everything after it.
        << QStringLiteral("-o") << QStringLiteral("ConnectTimeout=10")
        << QStringLiteral("-o") << QStringLiteral("ServerAliveInterval=15")
        << QStringLiteral("-o") << QStringLiteral("ServerAliveCountMax=3")
        << QStringLiteral("-o") << QStringLiteral("StrictHostKeyChecking=accept-new")
        << QStringLiteral("-o") << QStringLiteral("UserKnownHostsFile=") + sshDir + QStringLiteral("/known_hosts");
    if (m_authMode == QLatin1String("password")) {
        ssh << QStringLiteral("-o") << QStringLiteral("PreferredAuthentications=keyboard-interactive,password")
            << QStringLiteral("-o") << QStringLiteral("NumberOfPasswordPrompts=1");
        env.insert(QStringLiteral("SSH_ASKPASS"), self);
        env.insert(QStringLiteral("SSH_ASKPASS_REQUIRE"), QStringLiteral("force"));
    } else {
        ssh << QStringLiteral("-o") << QStringLiteral("BatchMode=yes");
        if (m_authMode == QLatin1String("ssh-key"))
            ssh << QStringLiteral("-o") << QStringLiteral("IdentitiesOnly=yes") << QStringLiteral("-i") << sshKeyPath();
    }
    // GIT_SSH_COMMAND would need a shell, GIT_SSH is run directly
    env.remove(QStringLiteral("GIT_SSH_COMMAND"));
    env.insert(QStringLiteral("GIT_SSH"), self);
    env.insert(QStringLiteral("GIT_SSH_VARIANT"), QStringLiteral("ssh"));
    env.insert(QString::fromLatin1(SshMarker), QStringLiteral("1"));
    env.insert(QString::fromLatin1(SshOptionsVariable), ssh.join(QLatin1Char('\n')));
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    // Entry names are paths, not patterns
    env.insert(QStringLiteral("GIT_LITERAL_PATHSPECS"), QStringLiteral("1"));
    // Output is matched against git's English messages
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    env.insert(QStringLiteral("GIT_ASKPASS"), self);
    env.insert(QString::fromLatin1(AskPassMarker), QStringLiteral("1"));
    if (!remoteHost.isEmpty()) {
        env.insert(QString::fromLatin1(HostVariable), remoteHost);
        env.insert(QString::fromLatin1(UsernameVariable), m_username);
        env.insert(QString::fromLatin1(PasswordVariable), m_password);
    }
    return env;
}

QStringList Git::configArgs() const
{
    QStringList args;
    args << QStringLiteral("-c") << QStringLiteral("credential.helper=");
    // Give up on an HTTP server that sends nothing for 30 seconds
    args << QStringLiteral("-c") << QStringLiteral("http.lowSpeedLimit=1")
         << QStringLiteral("-c") << QStringLiteral("http.lowSpeedTime=30");
    // Without this git makes up an author from the names of the user and the
    // phone, if the phone's name has a domain
    args << QStringLiteral("-c") << QStringLiteral("user.useConfigOnly=true");
    if (!m_authorName.isEmpty())
        args << QStringLiteral("-c") << QStringLiteral("user.name=") + m_authorName;
    if (!m_authorEmail.isEmpty())
        args << QStringLiteral("-c") << QStringLiteral("user.email=") + m_authorEmail;
    return args;
}

QProcess *Git::run(const QString &program, const QStringList &args, const QString &workDir,
              const ProcessCallback &callback, const QString &remoteHost)
{
    QProcess *process = new QProcess(this);
    process->setProcessEnvironment(environment(remoteHost));
    process->setWorkingDirectory(workDir);
    process->setProcessChannelMode(QProcess::MergedChannels);
    process->setStandardInputFile(QProcess::nullDevice());

    auto done = [process, callback](int exitCode, const QString &output) {
        process->deleteLater();
        callback(exitCode, output);
    };
    connect(process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            this, [process, done](int exitCode, QProcess::ExitStatus status) {
        // With its size, or Qt stops at the first NUL
        const QByteArray bytes = process->readAll();
        const QString output = QString::fromUtf8(bytes.constData(), bytes.size());
        done(status == QProcess::NormalExit ? exitCode : -1, output);
    });
    connect(process, &QProcess::errorOccurred, this, [process, program, done](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            done(-1, tr("Could not run %1: %2").arg(program, process->errorString()));
    });
    process->start(program, args);
    return process;
}

void Git::runGit(const QStringList &args, const ProcessCallback &callback, const QString &workDir)
{
    if (m_program.isEmpty()) {
        callback(-1, tr("git is not installed"));
        return;
    }
    run(m_program, configArgs() + args, workDir.isEmpty() ? m_workPath : workDir, callback);
}

void Git::runNetwork(const QStringList &args, const ProcessCallback &callback, const QString &workDir,
                     const QString &host)
{
    if (m_program.isEmpty()) {
        callback(-1, tr("git is not installed"));
        return;
    }
    if (m_finishing)
        return;
    m_networkProcess = run(m_program, configArgs() + args, workDir, [this, callback](int exitCode, const QString &output) {
        m_networkProcess = nullptr;
        if (!m_finishing)
            callback(exitCode, output);
    }, host);
}

QVariantMap Git::result(int exitCode, const QString &output)
{
    QVariantMap map;
    map.insert(QStringLiteral("ok"), exitCode == 0);
    if (exitCode != 0)
        map.insert(QStringLiteral("error"), isAuthorMissing(output)
                   ? tr("Set the git author name and email in settings") : errorText(output));
    return map;
}

Git::Callback Git::jsCallback(QJSValue callback)
{
    return [callback](const QVariantMap &result) { JsCallback::call(callback, result); };
}

void Git::add(OperationQueue *queue, const Operation &operation, const Callback &callback)
{
    queue->add([operation, callback](const OperationQueue::Next &next) {
        operation([callback, next](const QVariantMap &result) {
            if (callback)
                callback(result);
            next();
        });
    });
}

void Git::enqueue(const Operation &operation, const Callback &callback)
{
    add(&m_local, operation, callback);
}

void Git::enqueueChange(const Operation &operation, const Callback &callback)
{
    enqueue([this, operation](const Callback &done) {
        // What is under way already is someone else's, like pass in a terminal
        if (!isUnderWay()) {
            QFile marker(m_workPath + Marker);
            if (QFileInfo(m_workPath + QStringLiteral("/.git")).isDir())
                marker.open(QIODevice::WriteOnly);
        }
        operation([this, done](const QVariantMap &result) {
            if (!isUnderWay())
                QFile::remove(m_workPath + Marker);
            refreshUnsynced(m_workPath, [done, result]() { done(result); });
        });
    }, callback);
}

bool Git::isUnderWay() const
{
    for (const char *name : { "rebase-merge", "rebase-apply", "MERGE_HEAD", "index.lock" }) {
        if (QFileInfo(m_workPath + QStringLiteral("/.git/") + QLatin1String(name)).exists())
            return true;
    }
    return false;
}

void Git::repair(const Callback &callback)
{
    const Callback done = [this, callback](const QVariantMap &result) {
        // Not repaired, try again the next time
        if (!isUnderWay())
            QFile::remove(m_workPath + Marker);
        emit storeChanged();
        callback(result);
    };
    if (!QFileInfo(m_workPath + Marker).exists()) {
        callback(result(0, QString()));
        return;
    }
    QDir gitDir(m_workPath + QStringLiteral("/.git"));
    for (const QString &lock : gitDir.entryList(QStringList() << QStringLiteral("*.lock"), QDir::Files))
        gitDir.remove(lock);
    QDirIterator refLocks(gitDir.filePath(QStringLiteral("refs")), QStringList() << QStringLiteral("*.lock"),
                          QDir::Files, QDirIterator::Subdirectories);
    while (refLocks.hasNext())
        QFile::remove(refLocks.next());
    // Encrypted, but not moved into place
    QDirIterator it(m_workPath, QStringList() << QStringLiteral("*.gpg.tmp") << QStringLiteral("*.gpg.reencrypt")
                                              << QStringLiteral("*.gpg.reencrypt.tmp"),
                    QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext())
        QFile::remove(it.next());

    if (!isUnderWay()) {
        done(result(0, QString()));
        return;
    }
    const QString command = QFileInfo(gitDir.filePath(QStringLiteral("MERGE_HEAD"))).exists()
            ? QStringLiteral("merge") : QStringLiteral("rebase");
    // Everything was committed before it began. git doesn't overwrite files it
    // hadn't added yet when it was killed.
    runGit(QStringList() << QStringLiteral("add") << QStringLiteral("-A"),
           [this, command, done](int, const QString &) {
        runGit(QStringList() << command << QStringLiteral("--abort"),
               [done](int exitCode, const QString &output) { done(result(exitCode, output)); });
    });
}

void Git::enqueueNetwork(const Operation &operation, const Callback &callback)
{
    if (m_finishing)
        return;
    add(&m_network, [this, operation](const Callback &done) {
        const QString workPath = m_storePath;
        operation([this, workPath, done](const QVariantMap &result) {
            refreshUnsynced(workPath, [done, result]() { done(result); });
        });
    }, callback);
}

void Git::refreshUnsynced(const QString &workPath, const std::function<void()> &next)
{
    // For another store by now, or none
    if (workPath != m_storePath || !isRepository(workPath)) {
        next();
        return;
    }
    runGit(QStringList() << QStringLiteral("rev-list") << QStringLiteral("--count") << QStringLiteral("HEAD")
                         << QStringLiteral("--not") << QStringLiteral("--remotes=origin"),
           [this, next](int exitCode, const QString &output) {
        // Fails without a commit
        const bool hasUnsynced = exitCode == 0 && output.trimmed() != QLatin1String("0");
        if (hasUnsynced != m_hasUnsynced) {
            m_hasUnsynced = hasUnsynced;
            emit unsyncedChanged();
        }
        next();
    }, workPath);
}

void Git::finish()
{
    m_finishing = true;
    // Asked to stop, a clone removes what it has so far
    if (m_networkProcess) {
        m_networkProcess->terminate();
        m_networkProcess->waitForFinished(5000);
    }
    if (!m_local.isRunning())
        return;
    QEventLoop loop;
    connect(&m_local, &OperationQueue::runningChanged, &loop, &QEventLoop::quit);
    // Don't stay forever if git does
    QTimer::singleShot(30000, &loop, &QEventLoop::quit);
    loop.exec();
}

void Git::enqueueFor(const QString &workPath, const Operation &operation, const Callback &callback)
{
    enqueueChange([this, workPath, operation](const Callback &done) {
        if (m_workPath != workPath || m_finishing)
            done(result(1, tr("The store folder was changed")));
        else if (isUnderWay())
            // Committing or aborting could lose changes
            done(result(1, tr("Another git command, a merge or a rebase isn't finished in the store")));
        else
            operation(done);
    }, callback);
}

void Git::refreshRemoteUrl()
{
    enqueue([this](const Callback &done) {
        if (!isRepository(m_workPath)) {
            done(result(0, QString()));
            return;
        }
        runGit(QStringList() << QStringLiteral("config") << QStringLiteral("--get")
                             << QStringLiteral("remote.origin.url"),
               [done](int exitCode, const QString &output) {
            QVariantMap map = result(0, QString());
            map.insert(QStringLiteral("url"), exitCode == 0 ? output.trimmed() : QString());
            done(map);
        });
    }, [this](const QVariantMap &result) {
        showRemoteUrl(result.value(QStringLiteral("url")).toString());
    });
}

void Git::showRemoteUrl(const QString &url)
{
    if (url == m_remoteUrl)
        return;
    m_remoteUrl = url;
    emit remoteUrlChanged();
}

void Git::refreshAuthorKnown()
{
    if (!available())
        return;
    // What was asked last counts
    const int check = ++m_authorChecks;
    runGit(QStringList() << QStringLiteral("var") << QStringLiteral("GIT_COMMITTER_IDENT"),
           [this, check](int exitCode, const QString &) {
        const bool known = exitCode == 0;
        if (check != m_authorChecks || known == m_authorKnown)
            return;
        m_authorKnown = known;
        emit authorKnownChanged();
    }, isRepo() ? m_storePath : m_dataDir);
}

void Git::clone(const QString &url, QJSValue callback)
{
    const QString storePath = m_storePath;
    enqueueNetwork([this, url, storePath](const Callback &done) {
        QDir dir(storePath);
        if (dir.exists() && !dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty()) {
            // Not while the dialog that asks for this is still closing
            QTimer::singleShot(0, this, [done, storePath]() {
                done(result(1, tr("The store folder %1 is not empty").arg(storePath)));
            });
            return;
        }
        const QString parent = QFileInfo(storePath).absolutePath();
        QDir().mkpath(parent);
        runNetwork(QStringList() << QStringLiteral("clone") << QStringLiteral("--") << url << storePath,
               [this, done](int exitCode, const QString &output) {
            emit isRepoChanged();
            emit storeChanged();
            refreshRemoteUrl();
            done(result(exitCode, output));
        }, parent, hostOf(url));
    }, jsCallback(callback));
}

void Git::init(QJSValue callback)
{
    enqueueChange([this](const Callback &done) {
        QDir().mkpath(m_workPath);
        runGit(QStringList() << QStringLiteral("init"), [this, done](int exitCode, const QString &output) {
            emit isRepoChanged();
            if (exitCode != 0) {
                done(result(exitCode, output));
                return;
            }
            doCommit(QStringList() << QStringLiteral("."), tr("Initialize password store"), done);
        });
    }, jsCallback(callback));
}

void Git::commitChanges(QJSValue callback)
{
    enqueueFor(m_storePath, [this](const Callback &done) { commitAll(tr("Save uncommitted changes"), done); },
               jsCallback(callback));
}

void Git::change(const Change &change, const Callback &callback)
{
    enqueueChange([this, change](const Callback &done) { doChange(change, done); }, callback);
}

void Git::commitAndChange(const QStringList &paths, const Change &change, const Callback &callback)
{
    enqueueChange([this, paths, change](const Callback &done) {
        doCommit(paths, tr("Save uncommitted changes"), [this, change, done](const QVariantMap &saved) {
            if (saved.value(QStringLiteral("ok")).toBool())
                doChange(change, done);
            else
                done(saved);
        });
    }, callback);
}

void Git::doChange(const Change &change, const Callback &callback)
{
    change([this, callback](const QVariantMap &result, const QStringList &paths, const QString &message) {
        if (!result.value(QStringLiteral("ok")).toBool()) {
            callback(result);
            return;
        }
        doCommit(paths, message, [callback, result](const QVariantMap &committed) {
            // The change itself is done, only report the commit failing
            QVariantMap map = result;
            if (!committed.value(QStringLiteral("ok")).toBool())
                map.insert(QStringLiteral("gitError"), committed.value(QStringLiteral("error")));
            callback(map);
        });
    });
}

QString Git::deletedPath(const QString &storePath)
{
    return storePath + QStringLiteral(".deleted");
}

void Git::deleteStore(const Callback &callback)
{
    const QString storePath = m_storePath;
    enqueueNetwork([this, storePath](const Callback &done) {
        enqueueChange([this, storePath](const Callback &done) {
            if (m_workPath != storePath || m_storePath != storePath) {
                done(result(1, tr("The store folder was changed")));
                return;
            }
            // In one step, or a sync could delete on the server what is gone
            // already when the app is killed
            const QString deleted = deletedPath(storePath);
            if (QFileInfo(storePath).isSymLink() || !QDir(deleted).removeRecursively()
                || ::rename(QFile::encodeName(storePath).constData(), QFile::encodeName(deleted).constData()) != 0) {
                done(result(1, tr("Could not delete the store. Nothing was changed.")));
                return;
            }
            m_hasUnsynced = false;
            showRemoteUrl(QString());
            forgetPassword();
            refreshAuthorKnown();
            emit unsyncedChanged();
            emit isRepoChanged();
            emit storeChanged();
            QVariantMap map = result(0, QString());
            if (!QDir(deleted).removeRecursively())
                map.insert(QStringLiteral("error"),
                           tr("Some files could not be deleted. The app tries again when it starts."));
            done(map);
        }, done);
    }, callback);
}

void Git::checkServerCopy(QJSValue callback)
{
    enqueue([this](const Callback &done) {
        const auto finish = [done](const QString &copy) {
            QVariantMap map = result(0, QString());
            map.insert(QStringLiteral("copy"), copy);
            done(map);
        };
        if (!isRepository(m_workPath)) {
            finish(QStringLiteral("none"));
            return;
        }
        runGit(QStringList() << QStringLiteral("config") << QStringLiteral("--get")
                             << QStringLiteral("remote.origin.url"),
               [this, finish](int exitCode, const QString &) {
            // 1 means there is none, others that git can't tell
            if (exitCode != 0) {
                finish(exitCode == 1 ? QStringLiteral("none") : QStringLiteral("partial"));
                return;
            }
            // All, as HEAD isn't the store's branch during a rebase
            runGit(QStringList() << QStringLiteral("rev-list") << QStringLiteral("--count") << QStringLiteral("--all")
                                 << QStringLiteral("--not") << QStringLiteral("--remotes=origin"),
                   [this, finish](int exitCode, const QString &output) {
                if (exitCode != 0 || output.trimmed() != QLatin1String("0")) {
                    finish(QStringLiteral("partial"));
                    return;
                }
                runGit(QStringList() << QStringLiteral("status") << QStringLiteral("--porcelain"),
                       [finish](int exitCode, const QString &output) {
                    finish(exitCode == 0 && output.isEmpty() ? QStringLiteral("full") : QStringLiteral("partial"));
                });
            });
        });
    }, jsCallback(callback));
}

void Git::doCommit(const QStringList &paths, const QString &message, const Callback &callback)
{
    if (!isRepository(m_workPath)) {
        callback(result(0, QString()));
        return;
    }
    runGit(QStringList() << QStringLiteral("add") << QStringLiteral("-A") << QStringLiteral("--") << paths,
           [this, message, callback](int exitCode, const QString &output) {
        // Folders git never tracked, like empty ones, have nothing to commit
        if (exitCode != 0 && output.contains(QLatin1String("did not match any files"))) {
            callback(result(0, QString()));
            return;
        }
        if (exitCode != 0) {
            callback(result(exitCode, output));
            return;
        }
        runGit(QStringList() << QStringLiteral("commit") << QStringLiteral("-q") << QStringLiteral("-m") << message,
               [callback](int exitCode, const QString &output) {
            // Nothing staged isn't an error
            if (exitCode == 1 && (output.contains(QLatin1String("nothing to commit"))
                                  || output.contains(QLatin1String("nothing added to commit"))
                                  || output.contains(QLatin1String("no changes added to commit"))))
                exitCode = 0;
            callback(result(exitCode, output));
        });
    });
}

void Git::commitAll(const QString &message, const Callback &callback)
{
    if (!isRepository(m_workPath)) {
        callback(result(0, QString()));
        return;
    }
    // git wants to know the author even if there is nothing to commit
    runGit(QStringList() << QStringLiteral("status") << QStringLiteral("--porcelain"),
           [this, message, callback](int exitCode, const QString &output) {
        if (exitCode == 0 && output.isEmpty())
            callback(result(0, QString()));
        else
            doCommit(QStringList() << QStringLiteral("."), message, callback);
    });
}

void Git::withUpstream(const QString &workPath,
                       const std::function<void(const QString &remote, const QString &branch, bool known)> &next)
{
    runGit(QStringList() << QStringLiteral("for-each-ref")
                         << QStringLiteral("--format=%(HEAD)%09%(upstream:remotename)%09%(upstream:remoteref)%09%(refname)")
                         << QStringLiteral("refs/heads") << QStringLiteral("refs/remotes"),
           [next](int exitCode, const QString &output) {
        for (const QString &line : output.split(QLatin1Char('\n'))) {
            const QStringList parts = line.split(QLatin1Char('\t'));
            if (exitCode != 0 || parts.size() != 4 || parts.at(0) != QLatin1String("*") || parts.at(2).isEmpty())
                continue;
            const bool known = output.contains(QStringLiteral("\trefs/remotes/%1/").arg(parts.at(1)));
            if (known || parts.at(1) == QLatin1String("origin")) {
                next(parts.at(1), parts.at(2), known);
                return;
            }
        }
        next(QString(), QString(), false);
    }, workPath);
}

void Git::fetch(const QString &workPath, const Callback &callback)
{
    withUpstream(workPath, [this, workPath, callback](const QString &remote, const QString &branch, bool known) {
        if (branch.isEmpty())
            fetchBranch(workPath, QStringLiteral("origin"), QStringLiteral("HEAD"), false, callback);
        else
            fetchBranch(workPath, remote, branch, !known, callback);
    });
}

void Git::fetchBranch(const QString &workPath, const QString &remote, const QString &branch, bool orMain,
                      const Callback &callback)
{
    runNetwork(QStringList() << QStringLiteral("fetch") << remote << branch,
               [this, workPath, remote, branch, orMain, callback](int exitCode, const QString &output) {
        if (!output.contains(QLatin1String("couldn't find remote ref"))) {
            callback(result(exitCode, output));
            return;
        }
        // An empty server, or one with other branches only
        runNetwork(QStringList() << QStringLiteral("ls-remote") << QStringLiteral("--heads") << remote,
                   [this, workPath, remote, branch, orMain, callback](int exitCode, const QString &output) {
            QVariantMap map = result(exitCode, output);
            // ssh can add warnings to the output
            if (exitCode == 0 && !output.contains(QRegularExpression(QStringLiteral("[0-9a-f]{40}\trefs/heads/")))) {
                map.insert(QStringLiteral("empty"), true);
            } else if (exitCode == 0 && orMain) {
                fetchBranch(workPath, remote, QStringLiteral("HEAD"), false, callback);
                return;
            } else if (exitCode == 0) {
                map = result(1, branch == QLatin1String("HEAD")
                             ? tr("The server's main branch does not exist. Nothing was changed.")
                             : tr("The server doesn't have the branch %1 of this store. Nothing was changed.")
                               .arg(QString(branch).remove(QStringLiteral("refs/heads/"))));
            }
            callback(map);
        }, workPath, remoteHost());
    }, workPath, remoteHost());
}

void Git::checkFetched(const QString &workPath,
                       const std::function<void(const QVariantMap &result, bool hasCommit)> &callback)
{
    runGit(QStringList() << QStringLiteral("rev-parse") << QStringLiteral("--verify") << QStringLiteral("-q")
                         << QStringLiteral("HEAD"),
           [this, workPath, callback](int exitCode, const QString &) {
        if (exitCode != 0) {
            callback(result(0, QString()), false);
            return;
        }
        runGit(QStringList() << QStringLiteral("merge-base") << QStringLiteral("HEAD") << QStringLiteral("FETCH_HEAD"),
               [this, workPath, callback](int exitCode, const QString &output) {
            // 1 means they have no commit in common
            if (exitCode != 1) {
                callback(result(exitCode, output), true);
                return;
            }
            runGit(QStringList() << QStringLiteral("ls-tree") << QStringLiteral("-r") << QStringLiteral("--name-only")
                                 << QStringLiteral("-z") << QStringLiteral("FETCH_HEAD"),
                   [callback](int exitCode, const QString &output) {
                if (exitCode != 0) {
                    callback(result(exitCode, output), true);
                    return;
                }
                const QRegularExpression storeFile(QStringLiteral("(^|[/\\x00])\\.gpg-id\\x00|\\.gpg\\x00"));
                callback(result(1, output.contains(storeFile)
                                ? tr("The server has another store. Nothing was changed. To use that one, delete "
                                     "the store on this phone in Settings and clone it.")
                                : tr("The repository on the server isn't empty, but has no passwords. Nothing was "
                                     "changed. Use an empty repository.")), true);
            }, workPath);
        }, workPath);
    }, workPath);
}

// What git pull does after fetching. Not without a commit in common, that
// would mix two stores or replace one, and not leaving out what the server
// doesn't have, as git rebase alone does.
void Git::merge(const Callback &callback)
{
    checkFetched(m_workPath, [this, callback](const QVariantMap &checked, bool hasCommit) {
        if (!checked.value(QStringLiteral("ok")).toBool()) {
            callback(checked);
            return;
        }
        QStringList args;
        // Without a commit there is nothing to rebase
        if (m_rebaseOnPull && hasCommit)
            args << QStringLiteral("rebase") << QStringLiteral("FETCH_HEAD");
        else
            args << QStringLiteral("merge") << QStringLiteral("--no-edit") << QStringLiteral("FETCH_HEAD");
        runGit(args, [this, callback](int exitCode, const QString &output) {
            if (exitCode == 0) {
                emit storeChanged();
                callback(result(0, output));
                return;
            }
            // Don't leave the store in the middle of a rebase or merge
            const QString gitDir = m_workPath + QStringLiteral("/.git/");
            QStringList abort;
            if (QFileInfo(gitDir + QStringLiteral("rebase-merge")).exists()
                || QFileInfo(gitDir + QStringLiteral("rebase-apply")).exists())
                abort << QStringLiteral("rebase") << QStringLiteral("--abort");
            else if (QFileInfo(gitDir + QStringLiteral("MERGE_HEAD")).exists())
                abort << QStringLiteral("merge") << QStringLiteral("--abort");
            const QVariantMap failed = result(exitCode, output);
            if (abort.isEmpty()) {
                callback(failed);
                return;
            }
            runGit(abort, [this, callback, failed](int exitCode, const QString &) {
                emit storeChanged();
                QVariantMap map = failed;
                map.insert(QStringLiteral("unsolved"), true);
                map.insert(QStringLiteral("error"),
                           tr("Changes on the server conflict with yours, the pull was undone:\n%1")
                               .arg(failed.value(QStringLiteral("error")).toString()));
                if (exitCode != 0)
                    callback(map);
                else
                    keepBoth(map, callback);
            });
        });
    });
}

void Git::fetchAndMerge(const QString &workPath, const Callback &callback)
{
    fetch(workPath, [this, workPath, callback](const QVariantMap &fetched) {
        // A new server has nothing to merge yet
        if (fetched.value(QStringLiteral("empty")).toBool()) {
            callback(result(0, QString()));
            return;
        }
        if (!fetched.value(QStringLiteral("ok")).toBool()) {
            callback(fetched);
            return;
        }
        enqueueFor(workPath, [this](const Callback &done) { merge(done); }, callback);
    });
}

// Encrypted entries can't be merged. Where both sides changed one, this
// side's version is first committed under a name of its own, then the merge
// takes the server's. Of an entry deleted on one side the changed version stays.
void Git::keepBoth(const QVariantMap &failed, const Callback &callback)
{
    // This side's versions may be encrypted for keys that were removed from
    // the store, or not for ones that were added
    runGit(QStringList() << QStringLiteral("diff") << QStringLiteral("--name-only") << QStringLiteral("--no-renames")
                         << QStringLiteral("-z") << QStringLiteral("HEAD") << QStringLiteral("FETCH_HEAD"),
           [this, failed, callback](int exitCode, const QString &output) {
        if (exitCode != 0) {
            callback(failed);
            return;
        }
        for (const QString &path : output.split(QChar(0))) {
            if (QFileInfo(path).fileName() == QLatin1String(".gpg-id")) {
                QVariantMap map = failed;
                map.insert(QStringLiteral("error"),
                           tr("Entries and the store's keys both changed, the pull was undone. "
                              "Merge the changes on a computer."));
                callback(map);
                return;
            }
        }
        // Exits with 1 if there are conflicts
        runGit(mergeArgs(QStringLiteral("merge-tree"))
                       << QStringLiteral("--write-tree") << QStringLiteral("--no-messages") << QStringLiteral("-z")
                       << QStringLiteral("HEAD") << QStringLiteral("FETCH_HEAD"),
               [this, failed, callback](int exitCode, const QString &output) {
            Conflicts conflicts;
            if (exitCode != 0 && (exitCode != 1 || !parseConflicts(output, &conflicts))) {
                callback(failed);
                return;
            }
            const QString copyEnd = QDateTime::currentDateTime().toString(QStringLiteral("'-conflict-'yyyyMMdd-HHmmss"))
                    + QStringLiteral(".gpg");
            const QDir store(m_workPath);
            QStringList copies;
            for (const QString &name : conflicts.changed) {
                if (!QFile::copy(store.filePath(name + QStringLiteral(".gpg")), store.filePath(name + copyEnd))) {
                    for (const QString &copy : copies)
                        QFile::remove(store.filePath(copy));
                    callback(failed);
                    return;
                }
                copies << name + copyEnd;
            }

            const Callback done = [this, callback, conflicts](const QVariantMap &merged) {
                emit storeChanged();
                QVariantMap map = merged;
                map.insert(QStringLiteral("keptBoth"), conflicts.changed);
                if (merged.value(QStringLiteral("ok")).toBool())
                    map.insert(QStringLiteral("notDeleted"), conflicts.deleted);
                callback(map);
            };
            if (copies.isEmpty()) {
                mergeFetched(conflicts.deleted, done);
                return;
            }
            doCommit(copies, tr("Keep both versions of conflicting entries"),
                     [this, conflicts, copies, done, callback](const QVariantMap &committed) {
                if (committed.value(QStringLiteral("ok")).toBool()) {
                    mergeFetched(conflicts.deleted, done);
                    return;
                }
                // Or every pull until this is solved adds copies
                runGit(QStringList() << QStringLiteral("reset") << QStringLiteral("-q") << QStringLiteral("--") << copies,
                       [this, copies, callback, committed](int, const QString &) {
                    for (const QString &copy : copies)
                        QFile::remove(QDir(m_workPath).filePath(copy));
                    callback(committed);
                });
            });
        });
    });
}

QStringList Git::mergeArgs(const QString &command)
{
    // Without renames both commands see the same conflicts, and git must not
    // take an encrypted file for text and mix two of them
    return QStringList() << QStringLiteral("-c") << QStringLiteral("merge.renames=false")
                         << QStringLiteral("-c") << QStringLiteral("merge.default=binary") << command;
}

void Git::mergeFetched(const QStringList &deleted, const Callback &callback)
{
    // git refuses to overwrite an entry that something else changed meanwhile
    runGit(mergeArgs(QStringLiteral("merge")) << QStringLiteral("--no-edit") << QStringLiteral("-X")
                                              << QStringLiteral("theirs") << QStringLiteral("FETCH_HEAD"),
           [this, deleted, callback](int exitCode, const QString &output) {
        if (exitCode == 0 || !QFileInfo(m_workPath + QStringLiteral("/.git/MERGE_HEAD")).exists()) {
            callback(result(exitCode, output));
            return;
        }
        const Callback abort = [this, callback](const QVariantMap &failed) {
            runGit(QStringList() << QStringLiteral("merge") << QStringLiteral("--abort"),
                   [callback, failed](int, const QString &) { callback(failed); });
        };
        // Not a conflict, and adding no paths would add the whole store
        if (deleted.isEmpty()) {
            abort(result(exitCode, output));
            return;
        }
        // The merge left the changed versions of these in place
        QStringList paths;
        for (const QString &name : deleted)
            paths << name + QStringLiteral(".gpg");
        doCommit(paths, tr("Merge changes from the server"), [callback, abort](const QVariantMap &committed) {
            if (committed.value(QStringLiteral("ok")).toBool())
                callback(committed);
            else
                abort(committed);
        });
    });
}

void Git::doPush(const QString &workPath, const Callback &callback)
{
    const auto push = [this, workPath, callback](const QStringList &args) {
        runNetwork(QStringList() << QStringLiteral("push") << args, [callback](int exitCode, const QString &output) {
            // Nothing was committed yet, so there is nothing to push
            if (output.contains(QLatin1String("src refspec HEAD does not match any")))
                exitCode = 0;
            QVariantMap map = result(exitCode, output);
            // The server got other commits since the fetch, or during the push
            if (exitCode != 0 && (output.contains(QLatin1String("[rejected]"))
                                  || output.contains(QLatin1String("cannot lock ref"))))
                map.insert(QStringLiteral("behind"), true);
            callback(map);
        }, workPath, remoteHost());
    };
    withUpstream(workPath, [this, workPath, callback, push](const QString &remote, const QString &branch, bool known) {
        if (known) {
            push(QStringList() << remote << QStringLiteral("HEAD:") + branch);
            return;
        }
        // The server's main branch can have another name than the one here
        const auto pushToMain = [this, workPath, callback, push]() {
            runNetwork(QStringList() << QStringLiteral("ls-remote") << QStringLiteral("--symref")
                                     << QStringLiteral("origin") << QStringLiteral("HEAD"),
                       [callback, push](int exitCode, const QString &output) {
                if (exitCode != 0) {
                    callback(result(exitCode, output));
                    return;
                }
                const QRegularExpression symref(QStringLiteral("^ref: (refs/heads/\\S+)\tHEAD$"),
                                                QRegularExpression::MultilineOption);
                const QString main = symref.match(output).captured(1);
                push(QStringList() << QStringLiteral("--set-upstream") << QStringLiteral("origin")
                                   << (main.isEmpty() ? QStringLiteral("HEAD") : QStringLiteral("HEAD:") + main));
            }, workPath, remoteHost());
        };
        // Without a branch, as during a rebase, what is here may be unfinished
        runGit(QStringList() << QStringLiteral("symbolic-ref") << QStringLiteral("-q") << QStringLiteral("HEAD"),
               [callback, pushToMain](int exitCode, const QString &) {
            if (exitCode == 0)
                pushToMain();
            else
                callback(result(1, tr("The store is not on a branch")));
        }, workPath);
    });
}

void Git::pull(QJSValue callback)
{
    enqueueNetwork([this](const Callback &done) {
        const QString workPath = m_storePath;
        if (!isRepository(workPath)) {
            done(result(0, QString()));
            return;
        }
        // What isn't committed could be lost when a merge has to be undone
        enqueueFor(workPath, [this](const Callback &committed) { commitAll(tr("Sync"), committed); },
                   [this, workPath, done](const QVariantMap &committed) {
            if (committed.value(QStringLiteral("ok")).toBool())
                fetchAndMerge(workPath, done);
            else
                done(committed);
        });
    }, jsCallback(callback));
}

void Git::push(QJSValue callback)
{
    enqueueNetwork([this](const Callback &done) {
        const QString workPath = m_storePath;
        if (!isRepository(workPath)) {
            done(result(0, QString()));
            return;
        }
        // Only to a server that is empty or has this store
        fetch(workPath, [this, workPath, done](const QVariantMap &fetched) {
            if (fetched.value(QStringLiteral("empty")).toBool()) {
                doPush(workPath, done);
                return;
            }
            if (!fetched.value(QStringLiteral("ok")).toBool()) {
                done(fetched);
                return;
            }
            checkFetched(workPath, [this, workPath, done](const QVariantMap &checked, bool) {
                if (checked.value(QStringLiteral("ok")).toBool())
                    doPush(workPath, done);
                else
                    done(checked);
            });
        });
    }, jsCallback(callback));
}

void Git::sync(QJSValue callback)
{
    enqueueNetwork([this](const Callback &done) { doSync(done); }, jsCallback(callback));
}

void Git::syncLater(QJSValue callback)
{
    if (m_syncWaiting)
        return;
    m_syncWaiting = true;
    enqueueNetwork([this](const Callback &done) {
        m_syncWaiting = false;
        doSync(done);
    }, jsCallback(callback));
}

void Git::doSync(const Callback &callback)
{
    // Deleted while this waited
    if (!isRepository(m_storePath)) {
        callback(result(0, QString()));
        return;
    }
    // Forgotten while this waited
    if (needsPassword()) {
        callback(result(1, tr("The git password is needed")));
        return;
    }
    const QString workPath = m_storePath;
    enqueueFor(workPath, [this](const Callback &done) { commitAll(tr("Sync"), done); },
               [this, workPath, callback](const QVariantMap &committed) {
        if (committed.value(QStringLiteral("ok")).toBool())
            syncFetched(workPath, QVariantMap(), true, callback);
        else
            callback(committed);
    });
}

// before is the result of an earlier round, again allows one more
void Git::syncFetched(const QString &workPath, const QVariantMap &before, bool again, const Callback &callback)
{
    fetchAndMerge(workPath, [this, workPath, before, again, callback](const QVariantMap &pulled) {
        // What happened to entries, in all rounds
        const auto withEntries = [before, pulled](QVariantMap map) {
            for (const QString &key : { QStringLiteral("keptBoth"), QStringLiteral("notDeleted") }) {
                const QStringList entries = before.value(key).toStringList() + pulled.value(key).toStringList();
                map.insert(key, entries);
            }
            return map;
        };
        if (!pulled.value(QStringLiteral("ok")).toBool()) {
            callback(withEntries(pulled));
            return;
        }
        doPush(workPath, [this, workPath, again, callback, withEntries](const QVariantMap &pushed) {
            if (again && pushed.value(QStringLiteral("behind")).toBool())
                syncFetched(workPath, withEntries(QVariantMap()), false, callback);
            else
                callback(withEntries(pushed));
        });
    });
}

void Git::firstCommitted(const QString &blob, QJSValue callback)
{
    enqueue([this, blob](const Callback &done) {
        runGit(QStringList() << QStringLiteral("log") << QStringLiteral("--format=%at")
                             << QStringLiteral("--find-object=") + blob,
               [done](int exitCode, const QString &output) {
            QVariantMap map = result(exitCode, output);
            const QString oldest = output.trimmed().section(QLatin1Char('\n'), -1);
            if (exitCode == 0 && !oldest.isEmpty())
                map.insert(QStringLiteral("time"), QDateTime::fromMSecsSinceEpoch(oldest.toLongLong() * 1000));
            done(map);
        });
    }, jsCallback(callback));
}

void Git::log(QJSValue callback)
{
    enqueue([this](const Callback &done) {
        runGit(QStringList() << QStringLiteral("log") << QStringLiteral("-n") << QStringLiteral("200")
                             << QStringLiteral("--format=%H%x1f%an%x1f%at%x1f%s%x1e"),
               [done](int exitCode, const QString &output) {
            QVariantMap map = result(exitCode, output);
            QVariantList entries;
            if (exitCode == 0) {
                for (const QString &record : output.split(QChar(0x1e), QString::SkipEmptyParts)) {
                    const QStringList parts = record.trimmed().split(QChar(0x1f));
                    if (parts.size() < 4)
                        continue;
                    QVariantMap entry;
                    entry.insert(QStringLiteral("hash"), parts.at(0));
                    entry.insert(QStringLiteral("author"), parts.at(1));
                    entry.insert(QStringLiteral("time"), QDateTime::fromMSecsSinceEpoch(parts.at(2).toLongLong() * 1000));
                    entry.insert(QStringLiteral("message"), parts.at(3));
                    entries << entry;
                }
            }
            map.insert(QStringLiteral("entries"), entries);
            done(map);
        });
    }, jsCallback(callback));
}

void Git::setRemoteUrl(const QString &url, QJSValue callback)
{
    const QString workPath = m_storePath;
    // Not while a sync uses the old one
    enqueueNetwork([this, url, workPath](const Callback &done) {
        enqueueChange([this, url, workPath](const Callback &done) {
            if (m_workPath != workPath || m_storePath != workPath) {
                done(result(1, tr("The store folder was changed")));
                return;
            }
            runGit(QStringList() << QStringLiteral("config") << QStringLiteral("--get")
                                 << QStringLiteral("remote.origin.url"),
                   [this, url, done](int exitCode, const QString &output) {
                const QString oldUrl = output.trimmed();
                if (exitCode == 0 && oldUrl == url) {
                    done(result(0, QString()));
                    return;
                }
                const bool isNew = exitCode != 0;
                // First, so nothing counts as synced with the new one if the
                // app is killed in between
                forgetRemoteBranches([this, url, oldUrl, isNew, done](const QVariantMap &forgotten) {
                    if (!forgotten.value(QStringLiteral("ok")).toBool()) {
                        done(forgotten);
                        return;
                    }
                    runGit(QStringList() << QStringLiteral("remote")
                                         << (isNew ? QStringLiteral("add") : QStringLiteral("set-url"))
                                         << QStringLiteral("--") << QStringLiteral("origin") << url,
                           [this, url, oldUrl, isNew, done](int exitCode, const QString &output) {
                        if (exitCode == 0) {
                            if (hostOf(url) != hostOf(isNew ? QString() : oldUrl))
                                forgetPassword();
                            showRemoteUrl(url);
                        }
                        done(result(exitCode, output));
                    });
                });
            });
        }, done);
    }, jsCallback(callback));
}

void Git::forgetRemoteBranches(const Callback &callback)
{
    runGit(QStringList() << QStringLiteral("for-each-ref") << QStringLiteral("--format=%(refname:lstrip=2)")
                         << QStringLiteral("refs/remotes/origin"),
           [this, callback](int exitCode, const QString &output) {
        const QStringList branches = output.split(QLatin1Char('\n'), QString::SkipEmptyParts);
        if (exitCode != 0 || branches.isEmpty()) {
            callback(result(exitCode, output));
            return;
        }
        runGit(QStringList() << QStringLiteral("branch") << QStringLiteral("-d") << QStringLiteral("-r")
                             << QStringLiteral("--") << branches,
               [callback](int exitCode, const QString &output) { callback(result(exitCode, output)); });
    });
}

void Git::generateSshKey(QJSValue callback)
{
    const Callback cb = jsCallback(callback);
    const QString path = sshKeyPath();
    const QString newPath = path + QStringLiteral(".new");
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile::remove(newPath);
    QFile::remove(newPath + QStringLiteral(".pub"));
    run(QStringLiteral("ssh-keygen"),
        QStringList() << QStringLiteral("-q") << QStringLiteral("-t") << QStringLiteral("ed25519")
                      << QStringLiteral("-N") << QString() << QStringLiteral("-C")
                      << QStringLiteral("password-store@sailfishos") << QStringLiteral("-f") << newPath,
        m_dataDir, [this, cb, path, newPath](int exitCode, const QString &output) {
        // The old key stays until the new one exists
        if (exitCode == 0) {
            ::rename(QFile::encodeName(newPath + QStringLiteral(".pub")).constData(),
                     QFile::encodeName(path + QStringLiteral(".pub")).constData());
            ::rename(QFile::encodeName(newPath).constData(), QFile::encodeName(path).constData());
        } else {
            QFile::remove(newPath);
            QFile::remove(newPath + QStringLiteral(".pub"));
        }
        emit sshKeyChanged();
        cb(result(exitCode, output));
    });
}

void Git::importSshKey(const QString &path, QJSValue callback)
{
    const Callback cb = jsCallback(callback);
    const QString target = sshKeyPath();
    const QString newPath = target + QStringLiteral(".new");
    QDir().mkpath(QFileInfo(target).absolutePath());
    QFile::remove(newPath);
    if (!QFile::copy(path, newPath)) {
        cb(result(1, tr("Could not read %1").arg(path)));
        return;
    }
    QFile::setPermissions(newPath, QFile::ReadOwner | QFile::WriteOwner);
    // Deriving the public key also checks the private key is usable without a passphrase
    run(QStringLiteral("ssh-keygen"),
        QStringList() << QStringLiteral("-y") << QStringLiteral("-P") << QString() << QStringLiteral("-f") << newPath,
        m_dataDir, [this, cb, target, newPath](int exitCode, const QString &output) {
        QString publicKey;
        for (const QString &line : output.split(QLatin1Char('\n'))) {
            if (line.startsWith(QLatin1String("ssh-")) || line.startsWith(QLatin1String("ecdsa-"))
                || line.startsWith(QLatin1String("sk-")))
                publicKey = line.trimmed();
        }
        if (exitCode != 0 || publicKey.isEmpty()) {
            QFile::remove(newPath);
            cb(result(1, tr("Not a private key without a passphrase")));
            return;
        }
        QFile pub(target + QStringLiteral(".pub"));
        if (pub.open(QIODevice::WriteOnly | QIODevice::Truncate))
            pub.write(publicKey.toUtf8() + '\n');
        ::rename(QFile::encodeName(newPath).constData(), QFile::encodeName(target).constData());
        emit sshKeyChanged();
        cb(result(0, QString()));
    });
}

void Git::removeSshKey()
{
    QFile::remove(sshKeyPath());
    QFile::remove(sshKeyPath() + QStringLiteral(".pub"));
    emit sshKeyChanged();
}
