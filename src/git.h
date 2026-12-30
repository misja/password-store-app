#ifndef GIT_H
#define GIT_H

#include <QJSValue>
#include <QObject>
#include <QQueue>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <functional>

class QProcess;
class QProcessEnvironment;

// Runs items one at a time, in the order they were added
class OperationQueue : public QObject
{
    Q_OBJECT

public:
    typedef std::function<void()> Next;
    // Has to call next once it is done
    typedef std::function<void(const Next &next)> Item;

    explicit OperationQueue(QObject *parent = nullptr);
    void add(const Item &item);
    bool isRunning() const { return m_running; }

signals:
    void runningChanged();

private:
    void runNext();

    bool m_running;
    QQueue<Item> m_items;
};

// Runs the system git, with ssh using an app-private key and known_hosts.
// The sandbox has no shell, so this binary stands in for what git would run
// through one: it starts ssh with the app's options and answers password
// prompts as askpass helper.
class Git : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool available READ available CONSTANT)
    // Files are being changed or committed, or git asked for something
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // Fetching, pushing or cloning, and all that belongs to it
    Q_PROPERTY(bool syncing READ syncing NOTIFY syncingChanged)
    // There are commits the server doesn't have, as far as known
    Q_PROPERTY(bool unsynced READ unsynced NOTIFY unsyncedChanged)
    Q_PROPERTY(QString storePath READ storePath WRITE setStorePath NOTIFY storePathChanged)
    Q_PROPERTY(bool isRepo READ isRepo NOTIFY isRepoChanged)
    Q_PROPERTY(QString authMode READ authMode WRITE setAuthMode NOTIFY settingsChanged)
    Q_PROPERTY(QString username READ username WRITE setUsername NOTIFY settingsChanged)
    Q_PROPERTY(QString authorName READ authorName WRITE setAuthorName NOTIFY settingsChanged)
    Q_PROPERTY(QString authorEmail READ authorEmail WRITE setAuthorEmail NOTIFY settingsChanged)
    // Whether git has an author to commit with, from the app or its own
    // configuration. True until git was asked.
    Q_PROPERTY(bool authorKnown READ authorKnown NOTIFY authorKnownChanged)
    Q_PROPERTY(bool rebaseOnPull READ rebaseOnPull WRITE setRebaseOnPull NOTIFY settingsChanged)
    Q_PROPERTY(bool needsPassword READ needsPassword NOTIFY needsPasswordChanged)
    Q_PROPERTY(bool hasSshKey READ hasSshKey NOTIFY sshKeyChanged)
    Q_PROPERTY(QString publicSshKey READ publicSshKey NOTIFY sshKeyChanged)
    Q_PROPERTY(QString remoteUrl READ remoteUrl NOTIFY remoteUrlChanged)
    // remoteUrl without a password in it
    Q_PROPERTY(QString remoteUrlDisplay READ remoteUrlDisplay NOTIFY remoteUrlChanged)

public:
    typedef std::function<void(const QVariantMap &result)> Callback;
    // What a change did: result, and if ok the paths to commit and the message
    typedef std::function<void(const QVariantMap &result, const QStringList &paths, const QString &message)> Changed;
    typedef std::function<void(const Changed &changed)> Change;

    Git(const QString &dataDir, QObject *parent = nullptr);

    // Handles being run as GIT_SSH, GIT_ASKPASS or SSH_ASKPASS. Returns the
    // exit code, or -1 when this is the app itself.
    static int runHelper(int argc, char *argv[]);

    // Before the app exits: finishes what changes the store, and ends what
    // uses the network
    void finish();

    bool available() const { return !m_program.isEmpty(); }
    bool busy() const { return m_local.isRunning(); }
    bool syncing() const { return m_network.isRunning(); }
    bool unsynced() const { return m_hasUnsynced && !m_remoteUrl.isEmpty(); }
    QString storePath() const { return m_storePath; }
    void setStorePath(const QString &path);
    bool isRepo() const;
    QString authMode() const { return m_authMode; }
    void setAuthMode(const QString &mode);
    QString username() const { return m_username; }
    void setUsername(const QString &username);
    QString authorName() const { return m_authorName; }
    void setAuthorName(const QString &name);
    QString authorEmail() const { return m_authorEmail; }
    void setAuthorEmail(const QString &email);
    bool authorKnown() const { return m_authorKnown; }
    bool rebaseOnPull() const { return m_rebaseOnPull; }
    void setRebaseOnPull(bool rebase);
    bool needsPassword() const;
    bool hasSshKey() const;
    QString publicSshKey() const;
    QString remoteUrl() const { return m_remoteUrl; }
    QString remoteUrlDisplay() const;

    // Operations on the store's files run one at a time, in the order they
    // were asked for. They don't wait for the network. Outside a git
    // repository the files change just the same.

    // Runs change, which can take its time but must not ask the user for
    // anything, and commits what it did. Files in the store are only changed
    // this way, so never while git changes them. Gives change's result, with
    // gitError if only the commit failed.
    void change(const Change &change, const Callback &callback);
    // Commits paths as they are first, so all that change removes is in the
    // history
    void commitAndChange(const QStringList &paths, const Change &change, const Callback &callback);
    // Deletes the store's folder with its history, after what uses it now.
    // If ok, error can still say that not all files could be removed: they
    // are in deletedPath() then.
    void deleteStore(const Callback &callback);
    static QString deletedPath(const QString &storePath);

    // Without a repository, pull, push and sync do nothing.
    // All callback results have ok and error. Pull and sync also name
    // the entries that conflicted: keptBoth were changed on both sides, and
    // notDeleted were deleted on one side but changed on the other. When a
    // conflict could not be solved, unsolved is true.
    Q_INVOKABLE void clone(const QString &url, QJSValue callback);
    Q_INVOKABLE void init(QJSValue callback);
    // Commits what was saved but could not be committed
    Q_INVOKABLE void commitChanges(QJSValue callback);
    Q_INVOKABLE void pull(QJSValue callback);
    Q_INVOKABLE void push(QJSValue callback);
    Q_INVOKABLE void sync(QJSValue callback);
    // Syncs after a change. Does nothing, callback included, if a sync is
    // waiting to start already; one that is running may have missed the change.
    Q_INVOKABLE void syncLater(QJSValue callback);
    // Whether the server has all that is in the store, as far as known.
    // Result: copy is "none", "partial" or "full"
    Q_INVOKABLE void checkServerCopy(QJSValue callback);
    // Result: entries [{hash, author, time, message}]
    Q_INVOKABLE void log(QJSValue callback);
    // When a file with the content of blob was first committed. Result: time
    Q_INVOKABLE void firstCommitted(const QString &blob, QJSValue callback);
    Q_INVOKABLE void setRemoteUrl(const QString &url, QJSValue callback);
    Q_INVOKABLE void setPassword(const QString &password);
    Q_INVOKABLE void forgetPassword();
    Q_INVOKABLE void generateSshKey(QJSValue callback);
    Q_INVOKABLE void importSshKey(const QString &path, QJSValue callback);
    Q_INVOKABLE void removeSshKey();

signals:
    void busyChanged();
    void syncingChanged();
    void unsyncedChanged();
    void storePathChanged();
    void isRepoChanged();
    void settingsChanged();
    void authorKnownChanged();
    void needsPasswordChanged();
    void sshKeyChanged();
    void remoteUrlChanged();
    void storeChanged();

private:
    typedef std::function<void(int exitCode, const QString &output)> ProcessCallback;
    typedef std::function<void(const Callback &done)> Operation;

    void runGit(const QStringList &args, const ProcessCallback &callback, const QString &workDir = QString());
    // With the credentials for host. Does nothing more once the app exits.
    void runNetwork(const QStringList &args, const ProcessCallback &callback, const QString &workDir,
                    const QString &host);
    QProcess *run(const QString &program, const QStringList &args, const QString &workDir,
             const ProcessCallback &callback, const QString &remoteHost = QString());
    QProcessEnvironment environment(const QString &remoteHost) const;
    QStringList configArgs() const;
    // Runs operation after the ones before it, callback gets its result
    void enqueue(const Operation &operation, const Callback &callback);
    // The same for operations that change files or commit. A file in .git
    // marks that one runs, for repair() if the app is killed.
    void enqueueChange(const Operation &operation, const Callback &callback);
    // Whether a rebase, merge or other git command is under way
    bool isUnderWay() const;
    // Undoes what was under way when the app was killed
    void repair(const Callback &callback);
    // Like enqueue(), for operations that use the network. These leave the files
    // alone, but for the parts they pass to enqueueFor().
    void enqueueNetwork(const Operation &operation, const Callback &callback);
    static void add(OperationQueue *queue, const Operation &operation, const Callback &callback);
    // Like enqueueChange, but fails if the operations have moved on to
    // another store than workPath
    void enqueueFor(const QString &workPath, const Operation &operation, const Callback &callback);
    void refreshRemoteUrl();
    void showRemoteUrl(const QString &url);
    // What is known of the server, after its address changed
    void forgetRemoteBranches(const Callback &callback);
    void refreshAuthorKnown();
    void refreshUnsynced(const QString &workPath, const std::function<void()> &next);
    void doSync(const Callback &callback);
    // The remote and its branch that the current branch follows, or empty.
    // Not known if nothing was fetched from the remote yet, like after cloning
    // an empty repository or changing the address: it may not have the branch.
    void withUpstream(const QString &workPath,
                      const std::function<void(const QString &remote, const QString &branch, bool known)> &next);
    void doCommit(const QStringList &paths, const QString &message, const Callback &callback);
    void commitAll(const QString &message, const Callback &callback);
    void doChange(const Change &change, const Callback &callback);
    // fetch and push run in the network queue, merge in the other one
    // The result has empty set if the server has no branches yet
    void fetch(const QString &workPath, const Callback &callback);
    // With orMain the server's main branch if it doesn't have branch
    void fetchBranch(const QString &workPath, const QString &remote, const QString &branch, bool orMain,
                     const Callback &callback);
    // Fails if what was fetched and the store have no commit in common.
    // hasCommit is false as long as the store has none.
    void checkFetched(const QString &workPath,
                      const std::function<void(const QVariantMap &result, bool hasCommit)> &callback);
    void merge(const Callback &callback);
    void fetchAndMerge(const QString &workPath, const Callback &callback);
    void doPush(const QString &workPath, const Callback &callback);
    void syncFetched(const QString &workPath, const QVariantMap &before, bool again, const Callback &callback);
    // Merges FETCH_HEAD after a merge or rebase that conflicted and was undone
    void keepBoth(const QVariantMap &failed, const Callback &callback);
    void mergeFetched(const QStringList &deleted, const Callback &callback);
    static QStringList mergeArgs(const QString &command);
    QString remoteHost() const;
    QString sshKeyPath() const;
    static Callback jsCallback(QJSValue callback);
    static QVariantMap result(int exitCode, const QString &output);

    QString m_program;
    QString m_dataDir;
    QString m_storePath;
    // Where operations run. Follows m_storePath once the ones asked for
    // before it changed are done.
    QString m_workPath;
    QString m_authMode;
    QString m_username;
    QString m_authorName;
    QString m_authorEmail;
    bool m_authorKnown;
    int m_authorChecks;
    bool m_rebaseOnPull;
    QString m_password;
    QString m_remoteUrl;
    bool m_hasUnsynced;
    bool m_syncWaiting;
    bool m_finishing;
    QProcess *m_networkProcess;
    OperationQueue m_local;
    OperationQueue m_network;
};

#endif // GIT_H
