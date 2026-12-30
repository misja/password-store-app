#include "git.h"
#include "jscallback.h"
#include "passstore.h"
#include "passwordentry.h"
#include "passwordgenerator.h"
#include "qrscanner.h"
#include "pgp.h"

#include <QDirIterator>
#include <QEventLoop>
#include <QJSEngine>
#include <QPainter>
#include <QFile>
#include <QProcess>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QtTest>

class CoreTest : public QObject
{
    Q_OBJECT

private:
    QVariantMap wait(const std::function<void(const Pgp::Callback &)> &start)
    {
        QVariantMap result;
        QEventLoop loop;
        start([&](const QVariantMap &r) {
            result = r;
            loop.quit();
        });
        loop.exec();
        return result;
    }

    QByteArray gpg(const QStringList &args, const QByteArray &input = QByteArray())
    {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("GNUPGHOME"), m_gnupgHome.path());
        process.setProcessEnvironment(env);
        process.start(QStringLiteral("gpg"), QStringList() << QStringLiteral("--batch")
                                                           << QStringLiteral("--pinentry-mode")
                                                           << QStringLiteral("loopback") << args);
        process.write(input);
        process.closeWriteChannel();
        process.waitForFinished(60000);
        if (process.exitCode() != 0)
            qWarning() << process.readAllStandardError();
        return process.readAllStandardOutput();
    }

    // Calls a QJSValue-taking method and waits for its callback
    QVariantMap call(QJSEngine &engine, const std::function<void(QJSValue)> &start)
    {
        engine.globalObject().setProperty(QStringLiteral("done"), false);
        start(engine.evaluate(QStringLiteral("(function(r) { result = r; done = true; })")));
        if (!QTest::qWaitFor([&]() { return engine.globalObject().property(QStringLiteral("done")).toBool(); }, 30000))
            return QVariantMap();
        return engine.globalObject().property(QStringLiteral("result")).toVariant().toMap();
    }

    QString run(const QString &dir, const QStringList &args)
    {
        QProcess process;
        process.setWorkingDirectory(dir);
        process.start(QStringLiteral("git"), args);
        process.waitForFinished(30000);
        return QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    }

    // Applies changes to a repository, "path=content" writes a file, "-path"
    // deletes one, "path>target" makes a link, and "commit" commits
    void write(const QString &dir, const QStringList &changes)
    {
        for (const QString &item : changes) {
            if (item == "commit") {
                run(dir, QStringList() << "add" << "-A");
                run(dir, QStringList() << "-c" << "user.name=Test" << "-c" << "user.email=test@example.com"
                                       << "commit" << "-q" << "-m" << "change");
            } else if (item.startsWith('-')) {
                QVERIFY(QFile::remove(dir + '/' + item.mid(1)));
            } else if (item.contains('>')) {
                QFile::remove(dir + '/' + item.section('>', 0, 0));
                QVERIFY(QFile::link(item.section('>', 1), dir + '/' + item.section('>', 0, 0)));
            } else {
                const QString path = dir + '/' + item.section('=', 0, 0);
                QDir().mkpath(QFileInfo(path).path());
                QFile file(path);
                QVERIFY(file.open(QIODevice::WriteOnly));
                file.write(item.section('=', 1).toUtf8());
            }
        }
    }

    void change(const QString &dir, const QStringList &changes)
    {
        write(dir, changes + (QStringList() << "commit"));
    }

    // The files of a repository as "path=content", conflict times as TIME
    QStringList files(const QString &dir)
    {
        QStringList list;
        QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = QDir(dir).relativeFilePath(it.next());
            if (path.startsWith(".git/"))
                continue;
            QFile file(it.filePath());
            if (file.open(QIODevice::ReadOnly))
                list << path + '=' + QString::fromUtf8(file.readAll());
        }
        list.sort();
        return list.replaceInStrings(QRegularExpression("-conflict-\\d{8}-\\d{6}"), "-conflict-TIME");
    }

    // A phone and a laptop with the same store, and the server between them
    void makeStores(const QString &dir, const QStringList &content)
    {
        run(dir, QStringList() << "init" << "-q" << "--bare" << "remote.git");
        run(dir, QStringList() << "clone" << "-q" << "remote.git" << "store");
        change(dir + "/store", content);
        run(dir + "/store", QStringList() << "push" << "-q" << "--set-upstream" << "origin" << "HEAD");
        run(dir, QStringList() << "clone" << "-q" << "remote.git" << "laptop");
    }

    void changeOnLaptop(const QString &dir, const QStringList &changes)
    {
        run(dir + "/laptop", QStringList() << "pull" << "-q");
        change(dir + "/laptop", changes);
        run(dir + "/laptop", QStringList() << "push" << "-q");
    }

    void makeScript(const QString &path, const QByteArray &commands)
    {
        QDir().mkpath(QFileInfo(path).path());
        QFile script(path);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n" + commands + "\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }

    // Makes the server wait before it answers a fetch
    void makeServerSlow(const QString &dir, int seconds)
    {
        makeScript(dir + "/slow", "sleep " + QByteArray::number(seconds) + "; exec git-upload-pack \"$@\"");
        run(dir + "/store", QStringList() << "config" << "remote.origin.uploadpack" << dir + "/slow");
    }

    void setUpGit(Git &git, const QString &dir)
    {
        git.setAuthMode(QStringLiteral("none"));
        git.setAuthorName(QStringLiteral("Test"));
        git.setAuthorEmail(QStringLiteral("test@example.com"));
        git.setStorePath(dir + "/store");
    }

    // Commits files the test wrote, like a change of the store does
    void commit(Git &git, const QStringList &paths, QJSValue callback)
    {
        git.change([paths](const Git::Changed &changed) {
            QVariantMap map;
            map.insert("ok", true);
            changed(map, paths, "change");
        }, [callback](const QVariantMap &result) { JsCallback::call(callback, result); });
    }

    // Nothing uncommitted, no rebase or merge under way
    bool isSettled(const QString &store)
    {
        return run(store, QStringList() << "status" << "--porcelain").isEmpty()
                && !QFileInfo::exists(store + "/.git/rebase-merge") && !QFileInfo::exists(store + "/.git/rebase-apply")
                && !QFileInfo::exists(store + "/.git/MERGE_HEAD");
    }

    QTemporaryDir m_gnupgHome;
    QTemporaryDir m_data;

private slots:
    void parseFirstLinePassword()
    {
        const QVariantMap e = PasswordEntry::parse(QStringLiteral(
            "hunter2\nlogin: alice\nurl: https://example.com\nhttps://example.com/login\nsome note\n"));
        QCOMPARE(e.value("password").toString(), QStringLiteral("hunter2"));
        QCOMPARE(e.value("username").toString(), QStringLiteral("alice"));
        const QVariantList fields = e.value("fields").toList();
        QCOMPARE(fields.size(), 1);
        QCOMPARE(fields.first().toMap().value("key").toString(), QStringLiteral("url"));
        QCOMPARE(fields.first().toMap().value("value").toString(), QStringLiteral("https://example.com"));
        QCOMPARE(e.value("extraContent").toString(), QStringLiteral("https://example.com/login\nsome note"));
        QVERIFY(!e.value("hasTotp").toBool());
    }

    void parsePasswordField()
    {
        // Like pass, a later "secret:" line doesn't replace the first line
        QVariantMap e = PasswordEntry::parse(QStringLiteral("hunter2\nuser: bob\nsecret: blue\n"));
        QCOMPARE(e.value("password").toString(), QStringLiteral("hunter2"));
        QCOMPARE(e.value("username").toString(), QStringLiteral("bob"));
        QCOMPARE(e.value("fields").toList().size(), 1);
        // After a TOTP first line, a "password:" line is the password
        e = PasswordEntry::parse(QStringLiteral("otpauth://totp/x?secret=JBSWY3DPEHPK3PXP\nPassword:   s3cret\n"));
        QCOMPARE(e.value("password").toString(), QStringLiteral("s3cret"));
        QVERIFY(e.value("hasTotp").toBool());
    }

    void parseTotpOnly()
    {
        const QVariantMap e = PasswordEntry::parse(QStringLiteral(
            "otpauth://totp/ACME:alice?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ&issuer=ACME&digits=8&algorithm=SHA256\n"));
        QVERIFY(!e.value("hasPassword").toBool());
        QVERIFY(e.value("hasTotp").toBool());
        const QVariantMap totp = e.value("totp").toMap();
        QCOMPARE(totp.value("digits").toInt(), 8);
        QCOMPARE(totp.value("algorithm").toString(), QStringLiteral("SHA256"));
        QCOMPARE(totp.value("issuer").toString(), QStringLiteral("ACME"));
    }

    // RFC 6238 appendix B
    void totpVectors_data()
    {
        QTest::addColumn<QString>("secret");
        QTest::addColumn<QString>("algorithm");
        QTest::addColumn<qint64>("time");
        QTest::addColumn<QString>("code");
        const QString sha1 = QStringLiteral("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ");
        const QString sha256 = QStringLiteral("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZA");
        const QString sha512 = QStringLiteral(
            "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNA");
        QTest::newRow("sha1 59") << sha1 << "SHA1" << qint64(59) << "94287082";
        QTest::newRow("sha1 1111111109") << sha1 << "SHA1" << qint64(1111111109) << "07081804";
        QTest::newRow("sha256 1234567890") << sha256 << "SHA256" << qint64(1234567890) << "91819424";
        QTest::newRow("sha512 20000000000") << sha512 << "SHA512" << qint64(20000000000) << "47863826";
    }

    void totpVectors()
    {
        QFETCH(QString, secret);
        QFETCH(QString, algorithm);
        QFETCH(qint64, time);
        QFETCH(QString, code);
        QVariantMap totp;
        totp.insert("secret", secret);
        totp.insert("algorithm", algorithm);
        totp.insert("digits", 8);
        totp.insert("period", 30);
        QCOMPARE(PasswordEntry::totpCode(totp, time), code);
    }

    void totpShortSecret()
    {
        const QVariantMap e = PasswordEntry::parse(QStringLiteral("pw\ntotp: JBSW Y3DP EHPK 3PXP\n"));
        QVERIFY(e.value("hasTotp").toBool());
        QCOMPARE(PasswordEntry::totpCode(e.value("totp").toMap(), 0).length(), 6);
    }

    void editRoundTrip()
    {
        const QString content = QStringLiteral("totp: JBSWY3DPEHPK3PXP\nuser: bob\npassword: old\nnote\n");
        const QVariantMap split = PasswordEntry::splitForEdit(content);
        QCOMPARE(split.value("password").toString(), QStringLiteral("old"));
        QCOMPARE(PasswordEntry::joinForEdit(QStringLiteral("new"), split.value("rest").toString(),
                                            split.value("line").toInt(), split.value("prefix").toString()),
                 QStringLiteral("totp: JBSWY3DPEHPK3PXP\nuser: bob\npassword: new\nnote\n"));
        const QVariantMap first = PasswordEntry::splitForEdit(QStringLiteral("old\nsecret: blue\n"));
        QCOMPARE(PasswordEntry::joinForEdit(QStringLiteral("new"), first.value("rest").toString(),
                                            first.value("line").toInt(), first.value("prefix").toString()),
                 QStringLiteral("new\nsecret: blue\n"));
        const QVariantMap simple = PasswordEntry::splitForEdit(QStringLiteral("pw\nextra\n"));
        QCOMPARE(PasswordEntry::joinForEdit(QStringLiteral("pw2"), simple.value("rest").toString(),
                                            simple.value("line").toInt(), simple.value("prefix").toString()),
                 QStringLiteral("pw2\nextra\n"));
    }

    void generator()
    {
        PasswordGenerator generator;
        for (int i = 0; i < 50; ++i) {
            const QString pw = generator.classic(20, true, true, true, true, true);
            QCOMPARE(pw.length(), 20);
            QVERIFY(pw.contains(QRegularExpression("[0-9]")));
            QVERIFY(pw.contains(QRegularExpression("[A-Z]")));
            QVERIFY(pw.contains(QRegularExpression("[a-z]")));
            QVERIFY(pw.contains(QRegularExpression("[^0-9A-Za-z]")));
            QVERIFY(!pw.contains(QRegularExpression("[B8G6I1l0OQDS5Z2]")));
        }
        QVERIFY(generator.classic(2, true, true, true, false, false).isEmpty());
        QVERIFY(generator.classic(20, false, false, false, false, false).isEmpty());
        QCOMPARE(generator.classic(20, true, false, false, false, false).length(), 20);
    }

    void gpgInterop()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("gpg")).isEmpty())
            QSKIP("gpg not installed");
        gpg(QStringList() << "--passphrase" << "test" << "--quick-gen-key" << "Test User <test@example.com>"
                          << "default" << "default" << "never");
        const QByteArray secretKey = gpg(QStringList() << "--passphrase" << "test" << "--armor"
                                                       << "--export-secret-keys" << "test@example.com");
        QVERIFY(secretKey.contains("PGP PRIVATE KEY BLOCK"));

        const QString encrypted = m_data.filePath("gpg.gpg");
        gpg(QStringList() << "--trust-model" << "always" << "-r" << "test@example.com" << "-o" << encrypted
                          << "--encrypt",
            "correct horse\nuser: me\n");
        QVERIFY(QFile::exists(encrypted));

        Pgp pgp(m_data.filePath("keys"));
        QVariantMap r = wait([&](const Pgp::Callback &cb) { pgp.decrypt(encrypted, cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY(!r.value("needPassphrase").toBool());

        QFile keyFile(m_data.filePath("secret.asc"));
        QVERIFY(keyFile.open(QIODevice::WriteOnly));
        keyFile.write(secretKey);
        keyFile.close();
        // A key file encrypted with gpg --symmetric needs its passphrase first
        const QString encryptedKey = m_data.filePath("secret.key.gpg");
        gpg(QStringList() << "--passphrase" << "filepass" << "--symmetric" << "-o" << encryptedKey << keyFile.fileName());
        QVERIFY(QFile::exists(encryptedKey));
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        r = call(engine, [&](QJSValue cb) { pgp.importKeys(encryptedKey, "", cb); });
        QVERIFY(r.value("needPassphrase").toBool());
        r = call(engine, [&](QJSValue cb) { pgp.importKeys(encryptedKey, "nope", cb); });
        QVERIFY(r.value("needPassphrase").toBool());
        QCOMPARE(r.value("error").toString(), QStringLiteral("Wrong passphrase"));
        QCOMPARE(pgp.secretKeyCount(), 0);
        r = call(engine, [&](QJSValue cb) { pgp.importKeys(encryptedKey, "filepass", cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(r.value("imported").toInt(), 1);
        r = call(engine, [&](QJSValue cb) { pgp.importKeys(QStringLiteral("not a key"), "", cb); });
        QCOMPARE(r.value("error").toString(), QStringLiteral("No OpenPGP keys found"));
        r = wait([&](const Pgp::Callback &cb) { pgp.decrypt(encrypted, cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY(r.value("needPassphrase").toBool());
        QCOMPARE(r.value("keyName").toString(), QStringLiteral("Test User <test@example.com>"));
        QCOMPARE(pgp.secretKeyCount(), 1);

        pgp.setPassphrase(QStringLiteral("wrong"));
        r = wait([&](const Pgp::Callback &cb) { pgp.decrypt(encrypted, cb); });
        QVERIFY(r.value("needPassphrase").toBool());
        QVERIFY(!pgp.hasPassphrase());

        pgp.setPassphrase(QStringLiteral("test"));
        r = wait([&](const Pgp::Callback &cb) { pgp.decrypt(encrypted, cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(r.value("text").toString(), QStringLiteral("correct horse\nuser: me\n"));

        // And back: rnp encrypts, gpg decrypts. .gpg-id may hold an email.
        const QString ours = m_data.filePath("sub/ours.gpg");
        r = wait([&](const Pgp::Callback &cb) {
            pgp.encrypt(ours, QStringList() << "test@example.com", QStringLiteral("from rnp\n"), cb);
        });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(gpg(QStringList() << "--passphrase" << "test" << "--decrypt" << ours), QByteArray("from rnp\n"));

        r = wait([&](const Pgp::Callback &cb) {
            pgp.encrypt(ours, QStringList() << "nobody@example.com", QStringLiteral("x"), cb);
        });
        QVERIFY(!r.value("ok").toBool());
        QCOMPARE(r.value("missing").toStringList(), QStringList() << "nobody@example.com");

        // The keyring survives a restart
        Pgp reloaded(m_data.filePath("keys"));
        reloaded.setPassphrase(QStringLiteral("test"));
        r = wait([&](const Pgp::Callback &cb) { reloaded.decrypt(encrypted, cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
    }

    void storeAndGit()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("git")).isEmpty())
            QSKIP("git not installed");
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        git.setAuthMode(QStringLiteral("none"));
        git.setAuthorName(QStringLiteral("Test"));
        git.setAuthorEmail(QStringLiteral("test@example.com"));
        PassStore store(data.filePath("store"), &pgp, &git);

        QVariantMap r = call(engine, [&](QJSValue cb) { pgp.generateKey("Phone <phone@example.com>", "", cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        const QString fpr = r.value("fingerprint").toString();

        QVERIFY(!store.initialized());
        r = call(engine, [&](QJSValue cb) { store.init("", QStringList() << fpr, cb); });
        QVERIFY(r.value("ok").toBool());
        QVERIFY(store.initialized());
        r = call(engine, [&](QJSValue cb) { git.init(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QVERIFY(git.isRepo());

        r = call(engine, [&](QJSValue cb) { store.save("web/example.com", "pw1\nuser: me\n", "", "", cb); });
        QVERIFY2(r.value("ok").toBool() && !r.contains("gitError"), qPrintable(r.value("gitError").toString()));
        r = call(engine, [&](QJSValue cb) { store.save("web/example.com", "x\n", "", "", cb); });
        QVERIFY(!r.value("ok").toBool());
        r = call(engine, [&](QJSValue cb) { store.save("bank", "pw2\n", "", "", cb); });
        QVERIFY(r.value("ok").toBool());

        const QVariantList root = store.list("", PassStore::FolderFirst, false);
        QCOMPARE(root.size(), 2);
        QCOMPARE(root.at(0).toMap().value("path").toString(), QStringLiteral("web"));
        QCOMPARE(root.at(1).toMap().value("path").toString(), QStringLiteral("bank"));
        const QVariantList found = store.search("", "exm", PassStore::FolderFirst, false, true);
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.first().toMap().value("path").toString(), QStringLiteral("web/example.com"));
        QCOMPARE(store.search("", "exm", PassStore::FolderFirst, false, false).size(), 0);

        r = call(engine, [&](QJSValue cb) { store.decrypt("web/example.com", cb); });
        QCOMPARE(r.value("text").toString(), QStringLiteral("pw1\nuser: me\n"));

        r = call(engine, [&](QJSValue cb) { store.save("web/example.org", "pw3\n", "web/example.com", "", cb); });
        QVERIFY(r.value("ok").toBool() && !r.contains("gitError"));
        QVERIFY(!store.exists("web/example.com"));
        r = call(engine, [&](QJSValue cb) { store.move("web", "sites", "", cb); });
        QVERIFY(r.value("ok").toBool() && !r.contains("gitError"));
        QVERIFY(store.exists("sites/example.org"));
        r = call(engine, [&](QJSValue cb) { store.remove("bank", "", cb); });
        QVERIFY(r.value("ok").toBool() && !r.contains("gitError"));

        const QString storePath = data.filePath("store");
        QCOMPARE(run(storePath, QStringList() << "status" << "--porcelain"), QString());
        QCOMPARE(run(storePath, QStringList() << "rev-list" << "--count" << "HEAD"), QStringLiteral("6"));

        // Sync to an empty bare remote, then clone it as a second phone
        const QString remote = data.filePath("remote.git");
        run(data.path(), QStringList() << "init" << "--bare" << "-q" << remote);
        r = call(engine, [&](QJSValue cb) { git.setRemoteUrl(remote, cb); });
        QVERIFY(r.value("ok").toBool());
        QTRY_COMPARE(git.remoteUrl(), remote);
        r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));

        Git other(data.filePath("other"));
        other.setAuthMode(QStringLiteral("none"));
        other.setAuthorName(QStringLiteral("Other"));
        other.setAuthorEmail(QStringLiteral("other@example.com"));
        PassStore otherStore(data.filePath("other/store"), &pgp, &other);
        r = call(engine, [&](QJSValue cb) { other.clone(remote, cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QVERIFY(otherStore.initialized());
        r = call(engine, [&](QJSValue cb) { otherStore.save("new", "pw4\n", "", "", cb); });
        QVERIFY(r.value("ok").toBool());
        r = call(engine, [&](QJSValue cb) { other.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));

        r = call(engine, [&](QJSValue cb) { git.pull(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QVERIFY(store.exists("new"));

        r = call(engine, [&](QJSValue cb) { git.log(cb); });
        QCOMPARE(r.value("entries").toList().size(), 7);

        // Git operations queue: a save while a sync runs both commit
        engine.globalObject().setProperty("results", engine.newArray());
        const QJSValue collect = engine.evaluate("(function(r) { results.push(r); })");
        git.sync(collect);
        store.save("queued", "pw5\n", "", "", collect);
        QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 2, 30000);
        QVERIFY(engine.evaluate("results[0].ok && results[1].ok && !results[1].gitError").toBool());
        QCOMPARE(run(storePath, QStringList() << "status" << "--porcelain"), QString());

        // Both phones change the same entry: both versions can be decrypted
        r = call(engine, [&](QJSValue cb) { otherStore.save("new", "other\n", "new", "", cb); });
        r = call(engine, [&](QJSValue cb) { other.sync(cb); });
        QVERIFY(r.value("ok").toBool());
        r = call(engine, [&](QJSValue cb) { store.save("new", "mine\n", "new", "", cb); });
        r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(r.value("keptBoth").toStringList(), QStringList() << "new");
        const QVariantList copies = store.search("", "new-conflict-", PassStore::FolderFirst, false, true);
        QCOMPARE(copies.size(), 1);
        QVERIFY(isSettled(storePath));
        r = call(engine, [&](QJSValue cb) { store.decrypt("new", cb); });
        QCOMPARE(r.value("text").toString(), QStringLiteral("other\n"));
        r = call(engine, [&](QJSValue cb) { store.decrypt(copies.first().toMap().value("path").toString(), cb); });
        QCOMPARE(r.value("text").toString(), QStringLiteral("mine\n"));

        // Symbolic links could lead out of the store
        QDir().mkpath(data.filePath("outside"));
        QFile outsideFile(data.filePath("outside/keep"));
        QVERIFY(outsideFile.open(QIODevice::WriteOnly));
        outsideFile.close();
        QVERIFY(QFile::link(data.filePath("outside"), storePath + "/evil"));
        QVERIFY(!store.validatePath("evil").isEmpty());
        QVERIFY(!store.validatePath("evil/x").isEmpty());
        r = call(engine, [&](QJSValue cb) { store.remove("evil", "", cb); });
        QVERIFY(!r.value("ok").toBool());
        r = call(engine, [&](QJSValue cb) { store.save("evil/x", "pw\n", "", "", cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY(QFile::exists(data.filePath("outside/keep")));
        QVERIFY(!QFile::exists(data.filePath("outside/x.gpg")));
        QFile::remove(storePath + "/evil");
    }

    void conflicts_data()
    {
        QTest::addColumn<QStringList>("server");
        QTest::addColumn<QStringList>("phone");
        QTest::addColumn<QStringList>("expected");
        QTest::addColumn<QStringList>("keptBoth");
        QTest::addColumn<QStringList>("notDeleted");
        const QStringList none;
        // Every store starts with .gpg-id=K, a.gpg=base and b.gpg=base
        QTest::newRow("both edited")
                << (QStringList() << "a.gpg=server") << (QStringList() << "a.gpg=phone")
                << (QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=phone" << "a.gpg=server" << "b.gpg=base")
                << (QStringList() << "a") << none;
        QTest::newRow("edited in several commits")
                << (QStringList() << "a.gpg=server" << "b.gpg=server")
                << (QStringList() << "a.gpg=1" << "commit" << "a.gpg=2" << "commit" << "b.gpg=phone" << "c.gpg=new")
                << (QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=2" << "a.gpg=server"
                                  << "b-conflict-TIME.gpg=phone" << "b.gpg=server" << "c.gpg=new")
                << (QStringList() << "a" << "b") << none;
        QTest::newRow("both added, in a folder with a space and an accent")
                << (QStringList() << QString::fromUtf8("my caf\u00e9/x.gpg=server"))
                << (QStringList() << QString::fromUtf8("my caf\u00e9/x.gpg=phone"))
                << (QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=base"
                                  << QString::fromUtf8("my caf\u00e9/x-conflict-TIME.gpg=phone")
                                  << QString::fromUtf8("my caf\u00e9/x.gpg=server"))
                << (QStringList() << QString::fromUtf8("my caf\u00e9/x")) << none;
        QTest::newRow("deleted here")
                << (QStringList() << "a.gpg=server") << (QStringList() << "-a.gpg")
                << (QStringList() << ".gpg-id=K" << "a.gpg=server" << "b.gpg=base")
                << none << (QStringList() << "a");
        QTest::newRow("deleted on the server")
                << (QStringList() << "-a.gpg") << (QStringList() << "a.gpg=phone")
                << (QStringList() << ".gpg-id=K" << "a.gpg=phone" << "b.gpg=base")
                << none << (QStringList() << "a");
        QTest::newRow("all at once")
                << (QStringList() << "a.gpg=server" << "-b.gpg" << "c.gpg=server")
                << (QStringList() << "-a.gpg" << "b.gpg=phone" << "c.gpg=phone")
                << (QStringList() << ".gpg-id=K" << "a.gpg=server" << "b.gpg=phone"
                                  << "c-conflict-TIME.gpg=phone" << "c.gpg=server")
                << (QStringList() << "c") << (QStringList() << "a" << "b");
        QTest::newRow("same end result")
                << (QStringList() << "a.gpg=same") << (QStringList() << "a.gpg=other" << "commit" << "a.gpg=same")
                << (QStringList() << ".gpg-id=K" << "a.gpg=same" << "b.gpg=base")
                << none << none;
    }

    void conflicts()
    {
        QFETCH(QStringList, server);
        QFETCH(QStringList, phone);
        QFETCH(QStringList, expected);
        QFETCH(QStringList, keptBoth);
        QFETCH(QStringList, notDeleted);
        for (bool rebase : { true, false }) {
            QTemporaryDir data;
            QJSEngine engine;
            JsCallback::setEngine(&engine);
            const QString store = data.filePath("store");
            makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=base");
            Git git(data.path());
            setUpGit(git, data.path());
            git.setRebaseOnPull(rebase);

            changeOnLaptop(data.path(), server);
            change(store, phone);
            const QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
            QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
            QCOMPARE(files(store), expected);
            QCOMPARE(r.value("keptBoth").toStringList(), keptBoth);
            QCOMPARE(r.value("notDeleted").toStringList(), notDeleted);
            QVERIFY(isSettled(store));

            // The laptop gets the same, and there is nothing left to do
            run(data.filePath("laptop"), QStringList() << "pull" << "-q");
            QCOMPARE(files(data.filePath("laptop")), expected);
            const QString head = run(store, QStringList() << "rev-parse" << "HEAD");
            QVERIFY(call(engine, [&](QJSValue cb) { git.sync(cb); }).value("ok").toBool());
            QCOMPARE(run(store, QStringList() << "rev-parse" << "HEAD"), head);
        }
    }

    void unsolvedConflicts_data()
    {
        QTest::addColumn<QStringList>("server");
        QTest::addColumn<QStringList>("phone");
        const QString longName(245, 'x');
        QTest::newRow("keys changed on the server")
                << (QStringList() << ".gpg-id=L" << "a.gpg=server" << "b.gpg=server") << (QStringList() << "a.gpg=phone");
        QTest::newRow("keys changed here")
                << (QStringList() << "a.gpg=server") << (QStringList() << "sub/.gpg-id=L" << "a.gpg=phone");
        QTest::newRow("not an entry")
                << (QStringList() << "a.gpg=server" << "notes=server")
                << (QStringList() << "a.gpg=phone" << "notes=phone");
        QTest::newRow("link on the server") << (QStringList() << "a.gpg>/etc/hostname") << (QStringList() << "a.gpg=phone");
        QTest::newRow("link here") << (QStringList() << "a.gpg=server") << (QStringList() << "a.gpg>/etc/hostname");
        QTest::newRow("name too long for a copy")
                << (QStringList() << "a.gpg=server" << longName + ".gpg=server")
                << (QStringList() << "a.gpg=phone" << longName + ".gpg=phone");
        QTest::newRow("file against folder")
                << (QStringList() << "a.gpg=server" << "c.gpg/d.gpg=server")
                << (QStringList() << "a.gpg=phone" << "c.gpg=phone");
    }

    // The store stays as it was
    void unsolvedConflicts()
    {
        QFETCH(QStringList, server);
        QFETCH(QStringList, phone);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), server);
        change(store, phone);
        const QStringList before = files(store);
        const QString head = run(store, QStringList() << "rev-parse" << "HEAD");
        for (int i = 0; i < 2; ++i) {
            const QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
            QVERIFY(!r.value("ok").toBool());
            QVERIFY2(r.value("error").toString().contains("undone"), qPrintable(r.value("error").toString()));
            QCOMPARE(files(store), before);
            QCOMPARE(run(store, QStringList() << "rev-parse" << "HEAD"), head);
            QVERIFY(isSettled(store));
        }
    }

    // The conflict is solved but the push fails, then the next sync pushes
    void conflictThenFailedPush_data()
    {
        QTest::addColumn<QStringList>("later");
        QTest::addColumn<QString>("entry");
        QTest::newRow("server unchanged") << QStringList() << "a.gpg=server";
        QTest::newRow("server changed again") << (QStringList() << "a.gpg=later") << "a.gpg=later";
    }

    void conflictThenFailedPush()
    {
        QFETCH(QStringList, later);
        QFETCH(QString, entry);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(store, QStringList() << "a.gpg=phone");

        run(store, QStringList() << "remote" << "set-url" << "--push" << "origin" << data.filePath("missing"));
        QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY(!r.value("ok").toBool());
        QCOMPARE(r.value("keptBoth").toStringList().size(), 1);
        QVERIFY(isSettled(store));

        run(store, QStringList() << "remote" << "set-url" << "--push" << "origin" << data.filePath("remote.git"));
        if (!later.isEmpty())
            changeOnLaptop(data.path(), later);
        r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        const QStringList expected = QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=phone" << entry;
        QCOMPARE(files(store), expected);
        run(data.filePath("laptop"), QStringList() << "pull" << "-q");
        QCOMPARE(files(data.filePath("laptop")), expected);
    }

    // The app was closed after the copy was made, before the commit
    void conflictAfterInterruption()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(store, QStringList() << "a.gpg=phone");
        run(store, QStringList() << "fetch" << "-q");
        QVERIFY(QFile::copy(store + "/a.gpg", store + "/a-conflict-20260101-000000.gpg"));
        run(store, QStringList() << "checkout" << "FETCH_HEAD" << "--" << "a.gpg");
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QVERIFY(files(store).contains("a-conflict-TIME.gpg=phone"));
        QVERIFY(files(store).contains("a.gpg=server"));
        QVERIFY(isSettled(store));
    }

    // An entry saved after its copy was made, before the merge
    void saveDuringConflict()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(store, QStringList() << "a.gpg=phone");
        makeScript(store + "/.git/hooks/post-commit", "printf saved > a.gpg");

        QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY(!r.value("error").toString().contains("undone"));
        QCOMPARE(r.value("keptBoth").toStringList(), QStringList() << "a");
        const QStringList expected = QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=phone" << "a.gpg=saved";
        QCOMPARE(files(store), expected);

        QVERIFY(QFile::remove(store + "/.git/hooks/post-commit"));
        QTest::qWait(1100); // Copies are named by the second
        r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QVERIFY(files(store).contains("a-conflict-TIME.gpg=saved"));
        QVERIFY(files(store).contains("a-conflict-TIME.gpg=phone"));
        QVERIFY(files(store).contains("a.gpg=server"));
        QVERIFY(isSettled(store));
    }

    // Without a conflict, a merge that can't be committed leaves other changes alone
    void failedMergeCommit()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        git.setRebaseOnPull(false);
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(store, QStringList() << "c.gpg=phone");
        makeScript(store + "/.git/hooks/pre-merge-commit", "printf uncommitted > b.gpg; printf uncommitted > u.gpg; exit 1");
        const QStringList before = QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=uncommitted" << "c.gpg=phone"
                                                 << "u.gpg=uncommitted";
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.pull(cb); });
        QVERIFY(!r.value("ok").toBool());
        QCOMPARE(files(store), before);
        QVERIFY(!QFileInfo::exists(store + "/.git/MERGE_HEAD"));
    }

    // A pull of its own, without a branch to follow, then a push
    void conflictWithoutUpstream()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(store, QStringList() << "a.gpg=phone");
        run(store, QStringList() << "branch" << "--unset-upstream");
        QVariantMap r = call(engine, [&](QJSValue cb) { git.pull(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(r.value("keptBoth").toStringList().size(), 1);
        r = call(engine, [&](QJSValue cb) { git.push(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(files(store), QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=phone" << "a.gpg=server");
    }

    // A commit asked for during a sync waits until the conflict is solved
    void commitAfterConflict()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(store, QStringList() << "a.gpg=phone");
        engine.globalObject().setProperty("results", engine.newArray());
        const QJSValue collect = engine.evaluate("(function(r) { results.push(r); })");
        git.sync(collect);
        QFile added(store + "/c.gpg");
        QVERIFY(added.open(QIODevice::WriteOnly));
        added.write("new");
        added.close();
        commit(git, QStringList() << "c.gpg", collect);
        QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 2, 30000);
        QVERIFY(engine.evaluate("results[0].ok && results[1].ok").toBool());
        QCOMPARE(files(store), QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=phone" << "a.gpg=server"
                                             << "c.gpg=new");
        QVERIFY(isSettled(store));
    }

    // Committing doesn't wait for a slow server
    void commitDuringFetch()
    {
        for (bool rebase : { true, false }) {
            QTemporaryDir data;
            QJSEngine engine;
            JsCallback::setEngine(&engine);
            const QString store = data.filePath("store");
            makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
            Git git(data.path());
            setUpGit(git, data.path());
            git.setRebaseOnPull(rebase);
            changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
            makeServerSlow(data.path(), 6);
            engine.globalObject().setProperty("results", engine.newArray());
            git.sync(engine.evaluate("(function(r) { r.name = 'sync'; results.push(r); })"));
            QVERIFY(git.syncing());
            QTRY_VERIFY(!git.busy());
            write(store, QStringList() << "c.gpg=new");
            commit(git, QStringList() << "c.gpg", engine.evaluate("(function(r) { r.name = 'commit'; results.push(r); })"));
            QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 1, 5000);
            QVERIFY(engine.evaluate("results[0].name === 'commit' && results[0].ok").toBool());
            QVERIFY(git.syncing());
            QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 2, 30000);
            QVERIFY(engine.evaluate("results[1].ok").toBool());
            QTRY_VERIFY(!git.syncing());
            const QStringList expected = QStringList() << ".gpg-id=K" << "a.gpg=server" << "c.gpg=new";
            QCOMPARE(files(store), expected);
            QVERIFY(isSettled(store));
            run(data.filePath("laptop"), QStringList() << "pull" << "-q");
            QCOMPARE(files(data.filePath("laptop")), expected);
        }
    }

    // The phone may have the only copy of what the server lost
    void pullRewrittenHistory()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        const QString laptop = data.filePath("laptop");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        changeOnLaptop(data.path(), QStringList() << "removed.gpg=x");
        run(store, QStringList() << "pull" << "-q");
        change(store, QStringList() << "c.gpg=phone");
        run(laptop, QStringList() << "reset" << "-q" << "--hard" << "HEAD~1");
        change(laptop, QStringList() << "a.gpg=server");
        run(laptop, QStringList() << "push" << "-q" << "--force");
        Git git(data.path());
        setUpGit(git, data.path());
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.pull(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(files(store), QStringList() << ".gpg-id=K" << "a.gpg=server" << "c.gpg=phone"
                                             << "removed.gpg=x");
    }

    void cloneEmpty_data()
    {
        QTest::addColumn<bool>("laptopFirst");
        QTest::newRow("phone first") << false;
        // With a store of its own, on a branch with another name than the
        // one the clone follows
        QTest::newRow("laptop first") << true;
    }

    // The first sync of a store made in a cloned empty repository
    void cloneEmpty()
    {
        QFETCH(bool, laptopFirst);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        const QString remote = data.filePath("remote.git");
        run(data.path(), QStringList() << "init" << "-q" << "--bare" << remote);
        Git git(data.path());
        setUpGit(git, data.path());
        QVariantMap r = call(engine, [&](QJSValue cb) { git.clone(remote, cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        // Without anything to fetch or send
        r = call(engine, [&](QJSValue cb) { git.pull(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        if (laptopFirst) {
            run(data.path(), QStringList() << "clone" << "-q" << "remote.git" << "laptop");
            run(data.filePath("laptop"), QStringList() << "checkout" << "-q" << "-b" << "other");
            change(data.filePath("laptop"), QStringList() << "b.gpg=laptop");
            run(data.filePath("laptop"), QStringList() << "push" << "-q" << "origin" << "other");
            run(remote, QStringList() << "symbolic-ref" << "HEAD" << "refs/heads/other");
        }
        for (const QString &item : { QStringLiteral(".gpg-id=K"), QStringLiteral("a.gpg=phone") }) {
            write(path, QStringList() << item);
            r = call(engine, [&](QJSValue cb) { git.sync(cb); });
            QCOMPARE(r.value("ok").toBool(), !laptopFirst);
        }
        QCOMPARE(run(remote, QStringList() << "for-each-ref" << "--format=x").split('\n').size(), 1);
        run(data.path(), QStringList() << "clone" << "-q" << "remote.git" << "check");
        QCOMPARE(files(data.filePath("check")), laptopFirst ? QStringList() << "b.gpg=laptop"
                                                            : QStringList() << ".gpg-id=K" << "a.gpg=phone");
        QCOMPARE(files(path), QStringList() << ".gpg-id=K" << "a.gpg=phone");
    }

    // The branch is gone, another one must not take its place
    void pullMissingBranch()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        const QString laptop = data.filePath("laptop");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        const QString branch = run(laptop, QStringList() << "rev-parse" << "--abbrev-ref" << "HEAD");
        run(laptop, QStringList() << "checkout" << "-q" << "-b" << "other");
        change(laptop, QStringList() << "other.gpg=x");
        run(laptop, QStringList() << "push" << "-q" << "origin" << "other");
        run(data.filePath("remote.git"), QStringList() << "symbolic-ref" << "HEAD" << "refs/heads/other");
        run(laptop, QStringList() << "push" << "-q" << "origin" << ":" + branch);
        change(store, QStringList() << "c.gpg=phone");
        const QStringList before = files(store);
        Git git(data.path());
        setUpGit(git, data.path());
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY2(r.value("error").toString().contains("doesn't have the branch " + branch), qPrintable(r.value("error").toString()));
        QCOMPARE(files(store), before);
        QVERIFY(isSettled(store));
    }

    void pullWithoutCommit()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        QVERIFY(QDir(store).removeRecursively());
        run(data.path(), QStringList() << "init" << "-q" << "store");
        run(store, QStringList() << "remote" << "add" << "origin" << data.filePath("remote.git"));
        Git git(data.path());
        setUpGit(git, data.path());
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.pull(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(files(store), QStringList() << ".gpg-id=K" << "a.gpg=base");
    }

    // A store of its own, with the same keys, meets a server with entries
    void firstSyncToUsedServer()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        const QString remote = data.filePath("remote.git");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        const QString onServer = run(remote, QStringList() << "for-each-ref");
        QVERIFY(QDir(store).removeRecursively());
        run(data.path(), QStringList() << "init" << "-q" << "store");
        run(store, QStringList() << "remote" << "add" << "origin" << remote);
        change(store, QStringList() << ".gpg-id=K" << "c.gpg=phone");
        Git git(data.path());
        setUpGit(git, data.path());
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY2(r.value("error").toString().contains("another store"), qPrintable(r.value("error").toString()));
        QCOMPARE(files(store), QStringList() << ".gpg-id=K" << "c.gpg=phone");
        QCOMPARE(run(remote, QStringList() << "for-each-ref"), onServer);
    }

    void moveToServer_data()
    {
        QTest::addColumn<QString>("server");
        QTest::addColumn<QString>("error"); // Empty if the store can move there
        QTest::newRow("empty") << "empty" << "";
        QTest::newRow("same store") << "same" << "";
        QTest::newRow("same store, newer") << "newer" << "";
        QTest::newRow("same store, older") << "older" << "";
        QTest::newRow("same store, main branch renamed") << "renamed" << "";
        QTest::newRow("same store, on a branch that isn't main") << "mirror" << "";
        QTest::newRow("another store") << "other" << "another store";
        QTest::newRow("another store, keys in a folder only") << "folder" << "another store";
        QTest::newRow("another store on another branch") << "branch" << "another store";
        QTest::newRow("readme") << "readme" << "has no passwords";
        QTest::newRow("no main branch") << "headless" << "main branch does not exist";
    }

    // A synced store with a change gets another address
    void moveToServer()
    {
        QFETCH(QString, server);
        QFETCH(QString, error);
        const QStringList phone = QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=base" << "c.gpg=phone";
        for (const QString &action : { QStringLiteral("sync"), QStringLiteral("pull"), QStringLiteral("push") }) {
            for (bool rebase : { true, false }) {
                QTemporaryDir data;
                QJSEngine engine;
                JsCallback::setEngine(&engine);
                const QString store = data.filePath("store");
                const QString remote = data.filePath("new.git");
                const QString other = data.filePath("other");
                makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base" << "commit" << "b.gpg=base");
                run(data.path(), QStringList() << "init" << "-q" << "--bare" << "new.git");
                // ssh adds its warnings to what git says
                makeScript(data.filePath("warn"), "echo 'Warning: Permanently added refs/heads/' >&2; exec git-upload-pack \"$@\"");
                run(store, QStringList() << "config" << "remote.origin.uploadpack" << data.filePath("warn"));
                if (server == "same" || server == "newer" || server == "older" || server == "renamed"
                    || server == "mirror") {
                    run(data.path(), QStringList() << "clone" << "-q" << "laptop" << "other");
                    if (server == "newer")
                        change(other, QStringList() << "n.gpg=new");
                    if (server == "renamed")
                        run(other, QStringList() << "checkout" << "-q" << "-b" << "different");
                    if (server == "mirror")
                        run(other, QStringList() << "push" << "-q" << remote << "HEAD~1:refs/heads/different");
                    if (server == "older")
                        run(other, QStringList() << "reset" << "-q" << "--hard" << "HEAD~1");
                } else if (server != "empty") {
                    run(data.path(), QStringList() << "init" << "-q" << "other");
                    if (server == "branch" || server == "headless")
                        run(other, QStringList() << "checkout" << "-q" << "-b" << "different");
                    change(other, server == "readme" ? QStringList() << "README.md=x"
                                : server == "folder" ? QStringList() << "work/.gpg-id=K" << "README.md=x"
                                                     : QStringList() << ".gpg-id=K" << "a.gpg=other");
                }
                if (server != "empty")
                    run(other, QStringList() << "push" << "-q" << remote << "HEAD");
                if (server == "branch" || server == "renamed" || server == "mirror")
                    run(remote, QStringList() << "symbolic-ref" << "HEAD" << "refs/heads/different");
                if (server == "headless")
                    run(remote, QStringList() << "symbolic-ref" << "HEAD" << "refs/heads/missing");
                change(store, QStringList() << "c.gpg=phone");
                const QString onServer = run(remote, QStringList() << "for-each-ref");
                const QString onPhone = run(store, QStringList() << "rev-parse" << "HEAD");

                Git git(data.path());
                setUpGit(git, data.path());
                git.setRebaseOnPull(rebase);
                const auto act = [&](QJSValue cb) {
                    if (action == "sync")
                        git.sync(cb);
                    else if (action == "pull")
                        git.pull(cb);
                    else
                        git.push(cb);
                };
                QVariantMap r = call(engine, [&](QJSValue cb) { git.setRemoteUrl(remote, cb); });
                QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
                QCOMPARE(git.remoteUrl(), remote);
                QVERIFY(git.unsynced());
                r = call(engine, act);

                if (!error.isEmpty()) {
                    QVERIFY(!r.value("ok").toBool());
                    QVERIFY2(r.value("error").toString().contains(error), qPrintable(r.value("error").toString()));
                    QCOMPARE(run(remote, QStringList() << "for-each-ref"), onServer);
                    QCOMPARE(run(store, QStringList() << "rev-parse" << "HEAD"), onPhone);
                    QVERIFY(isSettled(store));
                    QVERIFY(git.unsynced());
                    // And back
                    r = call(engine, [&](QJSValue cb) { git.setRemoteUrl(data.filePath("remote.git"), cb); });
                    QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
                    r = call(engine, [&](QJSValue cb) { git.sync(cb); });
                    QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
                    QVERIFY(!git.unsynced());
                    QCOMPARE(files(store), phone);
                    run(data.filePath("laptop"), QStringList() << "pull" << "-q");
                    QCOMPARE(files(data.filePath("laptop")), phone);
                    continue;
                }
                // The server has more, so push alone is refused by git
                if (server == "newer" && action == "push") {
                    QVERIFY(!r.value("ok").toBool());
                    QCOMPARE(run(remote, QStringList() << "for-each-ref"), onServer);
                    continue;
                }
                QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
                const QStringList expected = server == "newer" ? phone + (QStringList() << "n.gpg=new") : phone;
                QCOMPARE(files(store), expected);
                QVERIFY(isSettled(store));
                QCOMPARE(git.unsynced(), action == "pull");
                if (action == "pull")
                    continue;
                const QString master = run(store, QStringList() << "rev-parse" << "--abbrev-ref" << "HEAD");
                const QString branch = server == "renamed" ? "different" : master;
                QCOMPARE(run(remote, QStringList() << "for-each-ref" << "--format=%(refname:short)"),
                         server == "mirror" ? "different\n" + master : branch);
                run(data.path(), QStringList() << "clone" << "-q" << "-b" << branch << "new.git" << "check");
                QCOMPARE(files(data.filePath("check")), expected);
                // It stays with that branch, also back at the old server
                for (const QString &address : { remote, data.filePath("remote.git") }) {
                    change(store, QStringList() << "last.gpg=" + address);
                    r = call(engine, [&](QJSValue cb) { git.setRemoteUrl(address, cb); });
                    QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
                    r = call(engine, [&](QJSValue cb) { git.sync(cb); });
                    QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
                    const QString dir = address == remote ? "check" : "laptop";
                    run(data.filePath(dir), QStringList() << "pull" << "-q");
                    QVERIFY(files(data.filePath(dir)).contains("last.gpg=" + address));
                }
            }
        }
    }

    // The sync that runs ends with the server it began with
    void changeAddressDuringSync()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        const QString remote = data.filePath("new.git");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        run(data.path(), QStringList() << "init" << "-q" << "--bare" << "new.git");
        change(store, QStringList() << "c.gpg=phone");
        makeServerSlow(data.path(), 2);
        Git git(data.path());
        setUpGit(git, data.path());
        QTRY_VERIFY(git.unsynced());
        git.sync(QJSValue());
        QVERIFY(git.syncing());
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.setRemoteUrl(remote, cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        run(data.filePath("laptop"), QStringList() << "pull" << "-q");
        QVERIFY(files(data.filePath("laptop")).contains("c.gpg=phone"));
        QCOMPARE(run(remote, QStringList() << "for-each-ref"), QString());
        QVERIFY(git.unsynced());
    }

    void changeAddressPassword_data()
    {
        QTest::addColumn<QString>("url");
        QTest::addColumn<bool>("forgotten");
        QTest::newRow("same host") << "https://one.example/renamed.git" << false;
        QTest::newRow("same address") << "https://one.example/store.git" << false;
        QTest::newRow("another host") << "https://two.example/store.git" << true;
    }

    void changeAddressPassword()
    {
        QFETCH(QString, url);
        QFETCH(bool, forgotten);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        makeStores(data.path(), QStringList() << ".gpg-id=K");
        run(data.filePath("store"), QStringList() << "remote" << "set-url" << "origin" << "https://one.example/store.git");
        Git git(data.path());
        setUpGit(git, data.path());
        git.setAuthMode(QStringLiteral("password"));
        git.setPassword(QStringLiteral("secret"));
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.setRemoteUrl(url, cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(git.needsPassword(), forgotten);
    }

    void deleteStore_data()
    {
        QTest::addColumn<QString>("state");
        QTest::newRow("synced") << "synced";
        QTest::newRow("no repository") << "plain";
        QTest::newRow("rebase not finished") << "rebase";
        QTest::newRow("left from last time") << "left";
        QTest::newRow("change and sync waiting") << "waiting";
    }

    void deleteStore()
    {
        QFETCH(QString, state);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        const QString remote = data.filePath("remote.git");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        if (state == "plain")
            QVERIFY(QDir(path + "/.git").removeRecursively());
        if (state == "rebase")
            QVERIFY(QDir().mkpath(path + "/.git/rebase-merge"));
        const QString onServer = run(remote, QStringList() << "for-each-ref");
        QSettings().setValue("used/x", 1);
        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        setUpGit(git, data.path());
        PassStore store(path, &pgp, &git);
        QVERIFY(store.inOwnFolder());
        if (state == "left")
            write(data.path(), QStringList() << "store.deleted/a.gpg=old");
        engine.globalObject().setProperty("synced", QJSValue());
        if (state == "waiting") {
            makeServerSlow(data.path(), 1);
            git.sync(QJSValue());
            write(path, QStringList() << "b.gpg=new");
            commit(git, QStringList() << "b.gpg", QJSValue());
        }
        QVariantMap r = call(engine, [&](QJSValue cb) {
            store.deleteStore(cb);
            git.syncLater(engine.evaluate("(function(r) { synced = r.ok; })"));
        });
        QVERIFY2(r.value("ok").toBool() && !r.contains("error"), qPrintable(r.value("error").toString()));
        QTRY_VERIFY(engine.evaluate("synced === true").toBool());
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(!QFileInfo::exists(Git::deletedPath(path)));
        QVERIFY(!store.initialized() && !git.isRepo() && !git.unsynced());
        QCOMPARE(git.remoteUrl(), QString());
        QVERIFY(!QSettings().contains("used/x"));
        if (state == "waiting") {
            run(data.filePath("laptop"), QStringList() << "pull" << "-q");
            QVERIFY(files(data.filePath("laptop")).contains("a.gpg=base"));
        } else {
            QCOMPARE(run(remote, QStringList() << "for-each-ref"), onServer);
        }
        r = call(engine, [&](QJSValue cb) { git.clone(remote, cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QVERIFY(store.initialized());
    }

    void deleteStoreRefused()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QStringList content = QStringList() << ".gpg-id=K" << "a.gpg=base";
        const QString path = data.filePath("store");
        makeStores(data.path(), content);
        Pgp pgp(data.filePath("keys"));
        // In a folder the user chose, with something of theirs next to it
        write(data.path(), QStringList() << "store.deleted/theirs=x");
        {
            Git git(data.path());
            setUpGit(git, data.path());
            PassStore store(data.filePath("own"), &pgp, &git);
            store.setRootPath(path);
            QVERIFY(!store.inOwnFolder());
            const QVariantMap r = call(engine, [&](QJSValue cb) { store.deleteStore(cb); });
            QVERIFY(!r.value("ok").toBool());
            QCOMPARE(files(path), content);
            QVERIFY(QFileInfo::exists(data.filePath("store.deleted/theirs")));
        }
        // A link to such a folder
        QVERIFY(QFile::link(path, data.filePath("link")));
        {
            Git git(data.path());
            setUpGit(git, data.path());
            PassStore store(data.filePath("link"), &pgp, &git);
            QVERIFY(!store.inOwnFolder());
            const QVariantMap r = call(engine, [&](QJSValue cb) { store.deleteStore(cb); });
            QVERIFY(!r.value("ok").toBool());
            QCOMPARE(files(path), content);
        }
        // Can't be moved away
        QVERIFY(QDir(data.filePath("store.deleted")).removeRecursively());
        {
            Git git(data.path());
            setUpGit(git, data.path());
            PassStore store(path, &pgp, &git);
            QVERIFY(QFile::setPermissions(data.path(), QFile::ReadOwner | QFile::ExeOwner));
            const QVariantMap r = call(engine, [&](QJSValue cb) { store.deleteStore(cb); });
            QVERIFY(QFile::setPermissions(data.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
            QVERIFY(!r.value("ok").toBool());
            QVERIFY(git.isRepo());
            QCOMPARE(files(path), content);
        }
    }

    void deleteStoreLeftFiles()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        const QString stuck = Git::deletedPath(path) + "/stuck";
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "stuck/a.gpg=base");
        Pgp pgp(data.filePath("keys"));
        {
            Git git(data.path());
            setUpGit(git, data.path());
            PassStore store(path, &pgp, &git);
            QVERIFY(QFile::setPermissions(path + "/stuck", QFile::ReadOwner | QFile::ExeOwner));
            const QVariantMap r = call(engine, [&](QJSValue cb) { store.deleteStore(cb); });
            QVERIFY(QFile::setPermissions(stuck, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
            QVERIFY(r.value("ok").toBool());
            QVERIFY(!r.value("error").toString().isEmpty());
            QVERIFY(!QFileInfo::exists(path));
            QVERIFY(QFileInfo::exists(stuck));
        }
        // Gone after the next start
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        QVERIFY(!QFileInfo::exists(Git::deletedPath(path)));
    }

    void checkServerCopy_data()
    {
        QTest::addColumn<QString>("state");
        QTest::addColumn<QString>("copy");
        QTest::newRow("no repository") << "plain" << "none";
        QTest::newRow("no server") << "local" << "none";
        QTest::newRow("synced") << "synced" << "full";
        QTest::newRow("never synced") << "never" << "partial";
        QTest::newRow("commit") << "commit" << "partial";
        QTest::newRow("uncommitted") << "uncommitted" << "partial";
        QTest::newRow("no commit yet") << "unborn" << "partial";
        QTest::newRow("another address") << "moved" << "partial";
        QTest::newRow("rebase stopped") << "rebase" << "partial";
        QTest::newRow("being saved") << "saving" << "partial";
        QTest::newRow("git can't tell") << "broken" << "partial";
    }

    void checkServerCopy()
    {
        QFETCH(QString, state);
        QFETCH(QString, copy);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        if (state == "plain")
            QVERIFY(QDir(store + "/.git").removeRecursively());
        if (state == "local")
            run(store, QStringList() << "remote" << "remove" << "origin");
        if (state == "never" || state == "unborn") {
            QVERIFY(QDir(store + "/.git").removeRecursively());
            run(store, QStringList() << "init" << "-q");
            run(store, QStringList() << "remote" << "add" << "origin" << data.filePath("remote.git"));
            if (state == "never")
                write(store, QStringList() << "commit");
        }
        if (state == "commit" || state == "rebase")
            change(store, QStringList() << "b.gpg=new");
        if (state == "rebase")
            run(store, QStringList() << "checkout" << "-q" << "--detach" << "HEAD~1");
        if (state == "uncommitted")
            write(store, QStringList() << "b.gpg=new");
        if (state == "broken")
            write(store, QStringList() << ".git/config=[");
        Git git(data.path());
        setUpGit(git, data.path());
        if (state == "moved") {
            const QVariantMap r = call(engine, [&](QJSValue cb) { git.setRemoteUrl(data.filePath("new.git"), cb); });
            QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        }
        if (state == "saving") {
            git.change([store, this](const Git::Changed &changed) {
                write(store, QStringList() << "b.gpg=new");
                changed(QVariantMap{ { "ok", true } }, QStringList() << "b.gpg", "change");
            }, Git::Callback());
        }
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.checkServerCopy(cb); });
        QCOMPARE(r.value("copy").toString(), copy);
    }

    // The server gets a commit between the fetch and the push
    void serverChangesDuringSync_data()
    {
        QTest::addColumn<bool>("always");
        QTest::newRow("once") << false;
        QTest::newRow("each time") << true;
    }

    void serverChangesDuringSync()
    {
        QFETCH(bool, always);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        change(store, QStringList() << "c.gpg=phone");
        makeScript(store + "/.git/hooks/pre-push",
                   QByteArray(always ? "" : "rm .git/hooks/pre-push\n")
                   + "unset GIT_DIR GIT_INDEX_FILE GIT_LITERAL_PATHSPECS\ncd ../laptop && git pull -q && echo x >> n.gpg && git add . "
                     "&& git -c user.name=T -c user.email=t@example.com commit -q -m change && git push -q");
        Git git(data.path());
        setUpGit(git, data.path());
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
        QCOMPARE(r.value("ok").toBool(), !always);
        QCOMPARE(run(data.filePath("laptop"), QStringList() << "rev-list" << "--count" << "HEAD"),
                 QString::number(always ? 3 : 2));
        QVERIFY(files(store).contains("c.gpg=phone"));
        QVERIFY(isSettled(store));
        run(data.filePath("laptop"), QStringList() << "pull" << "-q");
        QCOMPARE(files(data.filePath("laptop")).contains("c.gpg=phone"), !always);
    }

    // The store folder is changed while a sync runs in the old one
    void changeStoreDuringSync()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString store = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        change(data.filePath("other"), QStringList() << "x.gpg=other");
        run(data.filePath("other"), QStringList() << "init" << "-q");
        Git git(data.path());
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        makeServerSlow(data.path(), 1);
        const QVariantMap r = call(engine, [&](QJSValue cb) {
            git.sync(cb);
            git.setStorePath(data.filePath("other"));
        });
        QVERIFY(!r.value("ok").toBool());
        QCOMPARE(files(data.filePath("other")), QStringList() << "x.gpg=other");
        QVERIFY(files(store).contains("a.gpg=base"));
        QVERIFY(isSettled(store));
    }

    // The app was killed at some point of a sync: the store is as before it
    void repair_data()
    {
        QTest::addColumn<bool>("rebase");
        QTest::addColumn<QStringList>("left");
        QTest::addColumn<bool>("ours");
        const QStringList none;
        for (bool rebase : { true, false }) {
            const QByteArray name = rebase ? "rebase" : "merge";
            QTest::newRow(name) << rebase << none << true;
            QTest::newRow(name + ", lock") << rebase << (QStringList() << ".git/index.lock=") << true;
            QTest::newRow(name + ", files not added yet") << rebase << (QStringList() << "unadd" << ".git/index.lock=") << true;
            QTest::newRow(name + ", not ours") << rebase << none << false;
        }
    }

    void repair()
    {
        QFETCH(bool, rebase);
        QFETCH(QStringList, left);
        QFETCH(bool, ours);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server" << "new.gpg=server");
        change(path, QStringList() << "a.gpg=phone");
        change(path, QStringList() << "c.gpg=phone");
        const QStringList before = files(path);
        const QString head = run(path, QStringList() << "rev-parse" << "HEAD");
        run(path, QStringList() << "-c" << "user.name=T" << "-c" << "user.email=t@example.com" << "pull" << "-q"
                                << (rebase ? "--rebase" : "--no-rebase"));
        QVERIFY(!isSettled(path));
        if (left.removeOne("unadd"))
            run(path, QStringList() << "rm" << "-q" << "--cached" << "new.gpg");
        write(path, left);
        if (ours)
            write(path, QStringList() << ".git/password-store-app=" << "a.gpg.tmp=x" << "a.gpg.reencrypt=x");

        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        QTRY_VERIFY(!git.busy());
        if (!ours) {
            QVERIFY(!isSettled(path));
            // Nor after an operation of the app
            call(engine, [&](QJSValue cb) { commit(git, QStringList() << "x.gpg", cb); });
            QVERIFY(!QFileInfo::exists(path + "/.git/password-store-app"));
            return;
        }
        QVERIFY(isSettled(path));
        QCOMPARE(files(path), before);
        QCOMPARE(run(path, QStringList() << "rev-parse" << "HEAD"), head);
        QVERIFY(!run(path, QStringList() << "symbolic-ref" << "HEAD").isEmpty());
        QVERIFY(!QFileInfo::exists(path + "/.git/password-store-app"));
        const QVariantMap r = call(engine, [&](QJSValue cb) { setUpGit(git, data.path()); git.sync(cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(files(path), QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=phone" << "a.gpg=server"
                                            << "c.gpg=phone" << "new.gpg=server");
    }

    // Changes asked for while a merge or rebase runs are made after it
    void changesDuringMerge_data()
    {
        QTest::addColumn<bool>("rebase");
        QTest::addColumn<bool>("conflict");
        QTest::newRow("rebase") << true << false;
        QTest::newRow("rebase, undone") << true << true;
        QTest::newRow("merge") << false << false;
        QTest::newRow("merge, conflict") << false << true;
    }

    void changesDuringMerge()
    {
        QFETCH(bool, rebase);
        QFETCH(bool, conflict);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        Pgp pgp(data.filePath("keys"));
        const QString fpr = call(engine, [&](QJSValue cb) { pgp.generateKey("Phone <phone@example.com>", "", cb); })
                .value("fingerprint").toString();
        makeStores(data.path(), QStringList() << ".gpg-id=" + fpr << "a.gpg=base" << "b.gpg=base" << "d.gpg=base"
                                              << "x/e.gpg=base");
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(path, QStringList() << (conflict ? "a.gpg=phone" : "c.gpg=phone"));
        // Each command that changes the files says so, and takes a while
        const QByteArray mark = "[ -e ../merging ] || { touch ../merging; sleep 1; }";
        makeScript(path + "/.git/hooks/pre-rebase", mark);
        makeScript(path + "/.git/hooks/pre-merge-commit", mark);
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        setUpGit(git, data.path());
        git.setRebaseOnPull(rebase);
        engine.globalObject().setProperty("results", engine.newArray());
        const QJSValue collect = engine.evaluate("(function(r) { results.push(r); })");
        git.sync(collect);
        QTRY_VERIFY_WITH_TIMEOUT(git.busy() && QFileInfo::exists(data.filePath("merging")), 10000);
        store.save("new", "pw\n", "", "", collect);
        store.move("x", "y", "", collect);
        store.remove("d", "", collect);
        store.save("b", "edit\n", "b", "", collect);
        QVERIFY(store.exists("d") && store.exists("x/e") && !store.exists("new"));
        QVERIFY(files(path).contains("b.gpg=base"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 5, 30000);
        QVERIFY(engine.evaluate("results.every(function(r) { return r.ok && !r.gitError })").toBool());
        QVERIFY(isSettled(path));
        QVERIFY(store.exists("new") && store.exists("y/e") && !store.exists("d") && !store.exists("x/e"));
        QVERIFY(files(path).contains("a.gpg=server"));
        QCOMPARE(files(path).contains("a-conflict-TIME.gpg=phone"), conflict);
        const QVariantMap r = call(engine, [&](QJSValue cb) { store.decrypt("b", cb); });
        QCOMPARE(r.value("text").toString(), QStringLiteral("edit\n"));
    }

    // An entry changed by a sync after the user opened it
    void changeOutdated()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        Pgp pgp(data.filePath("keys"));
        const QString fpr = call(engine, [&](QJSValue cb) { pgp.generateKey("Phone <phone@example.com>", "", cb); })
                .value("fingerprint").toString();
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        setUpGit(git, data.path());
        call(engine, [&](QJSValue cb) { store.init("", QStringList() << fpr, cb); });
        call(engine, [&](QJSValue cb) { git.init(cb); });
        const auto save = [&](const QString &to, const QString &text, const QString &from, const QString &blob) {
            return call(engine, [&](QJSValue cb) { store.save(to, text, from, blob, cb); });
        };
        const auto text = [&](const QString &entry) {
            return call(engine, [&](QJSValue cb) { store.decrypt(entry, cb); }).value("text").toString();
        };
        const QString old = save("a", "1\n", "", "").value("blob").toString();
        QCOMPARE(call(engine, [&](QJSValue cb) { store.decrypt("a", cb); }).value("blob").toString(), old);
        QCOMPARE(old, run(path, QStringList() << "rev-parse" << "HEAD:a.gpg"));
        // An entry that links to another one isn't taken for deleted
        QVERIFY(QFile::link("a.gpg", path + "/link.gpg"));
        QCOMPARE(store.blobOf("link"), old);
        QVERIFY(QFile::remove(path + "/link.gpg"));

        // A second edit starts from the first
        QVariantMap r = save("a", "2\n", "a", old);
        QCOMPARE(r.value("path").toString(), QStringLiteral("a"));
        r = save("a", "3\n", "a", r.value("blob").toString());
        QCOMPARE(r.value("path").toString(), QStringLiteral("a"));
        QCOMPARE(text("a"), QStringLiteral("3\n"));

        // Both stay, also twice in one second
        for (int i = 1; i <= 2; ++i) {
            r = save("a", QString("edit %1\n").arg(i), "a", old);
            QVERIFY(r.value("ok").toBool() && !r.contains("gitError"));
            QCOMPARE(r.value("keptBoth").toStringList(), QStringList() << "a");
            QCOMPARE(text(r.value("path").toString()), QString("edit %1\n").arg(i));
            QCOMPARE(text("a"), QStringLiteral("3\n"));
            QCOMPARE(store.versions("a").size(), i + 1);
        }
        QCOMPARE(store.conflicted(), QStringList() << "a");

        // Renamed: the old one stays too
        r = save("b", "renamed\n", "a", old);
        QCOMPARE(r.value("notDeleted").toStringList(), QStringList() << "a");
        QCOMPARE(text("b"), QStringLiteral("renamed\n"));
        QCOMPARE(text("a"), QStringLiteral("3\n"));

        // Not what the user saw, so not removed or moved
        r = call(engine, [&](QJSValue cb) { store.remove("a", old, cb); });
        QVERIFY(r.value("error").toString().contains("has changed"));
        r = call(engine, [&](QJSValue cb) { store.move("a", "c", old, cb); });
        QVERIFY(r.value("error").toString().contains("has changed"));
        QCOMPARE(text("a"), QStringLiteral("3\n"));

        // Deleted meanwhile: the edit brings it back
        r = call(engine, [&](QJSValue cb) { store.remove("b", store.blobOf("b"), cb); });
        QVERIFY(r.value("ok").toBool());
        r = save("b", "back\n", "b", old);
        QCOMPARE(r.value("path").toString(), QStringLiteral("b"));
        QCOMPARE(text("b"), QStringLiteral("back\n"));

        // The same for one that also gets another name
        r = save("b2", "back again\n", "gone", old);
        QVERIFY(r.value("ok").toBool() && !r.contains("gitError"));
        QCOMPARE(text("b2"), QStringLiteral("back again\n"));
        QVERIFY(isSettled(path));

        // A new entry that got the same name meanwhile
        r = save("b", "new\n", "", "");
        QVERIFY(!r.value("ok").toBool());
        QCOMPARE(text("b"), QStringLiteral("back\n"));
        QVERIFY(isSettled(path));

        // Closing the app finishes a save, and a second one behind it
        store.save("e", "last\n", "", "", QJSValue());
        store.save("f", "last\n", "", "", QJSValue());
        git.finish();
        QVERIFY(store.exists("e") && store.exists("f"));
        QVERIFY(isSettled(path));
    }

    // Each change gets a sync that starts after it, but not each its own
    void syncLater()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        Git git(data.path());
        setUpGit(git, data.path());
        makeServerSlow(data.path(), 4);
        engine.globalObject().setProperty("results", engine.newArray());
        const QJSValue collect = engine.evaluate("(function(r) { results.push(r); })");
        const auto add = [&](const QString &name) {
            write(path, QStringList() << name + "=new");
            call(engine, [&](QJSValue cb) { commit(git, QStringList() << name, cb); });
            QVERIFY(git.unsynced());
            git.syncLater(collect);
        };
        QTRY_VERIFY(!git.busy());
        QVERIFY(!git.unsynced());
        for (const QString &name : { QStringLiteral("b.gpg"), QStringLiteral("c.gpg"), QStringLiteral("d.gpg") })
            add(name);
        QTRY_VERIFY_WITH_TIMEOUT(!git.syncing(), 30000);
        QCOMPARE(engine.evaluate("results.length").toInt(), 2);
        QVERIFY(engine.evaluate("results[0].ok && results[1].ok").toBool());
        QVERIFY(!git.unsynced());
        run(data.filePath("laptop"), QStringList() << "pull" << "-q");
        QCOMPARE(files(data.filePath("laptop")), files(path));
    }

    // What the user can do while an automatic sync waits for the server
    void changesDuringSync()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        Pgp pgp(data.filePath("keys"));
        const auto key = [&](const QString &name, const QString &passphrase) {
            return call(engine, [&](QJSValue cb) { pgp.generateKey(name + " <key@example.com>", passphrase, cb); })
                    .value("fingerprint").toString();
        };
        const QString locked = key("Locked", "secret");
        const QString open = key("Open", "");
        makeStores(data.path(), QStringList() << ".gpg-id=" + locked << "team/.gpg-id=" + open);
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        setUpGit(git, data.path());
        call(engine, [&](QJSValue cb) { store.save("a", "text\n", "", "", cb); });
        makeServerSlow(data.path(), 8);
        pgp.forgetPassphrase();
        engine.globalObject().setProperty("results", engine.newArray());
        const QJSValue collect = engine.evaluate("(function(r) { results.push(r); })");
        git.syncLater(collect);
        QTRY_VERIFY(git.syncing() && !git.busy());

        // The passphrase is asked for outside the queue, then it is tried again
        QVariantMap r = call(engine, [&](QJSValue cb) { store.move("a", "team/a", "", cb); });
        QVERIFY(!r.value("ok").toBool() && r.value("needPassphrase").toBool());
        QVERIFY(store.exists("a") && !store.exists("team/a"));
        pgp.setPassphrase("secret");
        r = call(engine, [&](QJSValue cb) { store.move("a", "team/a", "", cb); });
        QVERIFY2(r.value("ok").toBool() && !r.contains("gitError"), qPrintable(r.value("error").toString()));

        // A save asked for right after other keys uses these
        store.init("", QStringList() << open, collect);
        store.save("b", "text\n", "", "", collect);
        git.pull(collect);
        QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 2, 5000);
        QVERIFY(git.syncing());
        pgp.forgetPassphrase();
        for (const QString &entry : { QStringLiteral("team/a"), QStringLiteral("b") }) {
            r = call(engine, [&](QJSValue cb) { store.decrypt(entry, cb); });
            QCOMPARE(r.value("text").toString(), QStringLiteral("text\n"));
        }

        // Then the sync and the pull end, in that order
        QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 4, 40000);
        QVERIFY(engine.evaluate("results.every(function(r) { return r.ok && !r.gitError })").toBool());
        QVERIFY(isSettled(path));
        QVERIFY(call(engine, [&](QJSValue cb) { git.sync(cb); }).value("ok").toBool());
        QVERIFY(!git.unsynced());
        run(data.filePath("laptop"), QStringList() << "pull" << "-q");
        QCOMPARE(files(data.filePath("laptop")), files(path));
    }

    void unsynced()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        const QString remote = data.filePath("remote.git");
        run(path, QStringList() << "remote" << "set-url" << "origin" << data.filePath("missing"));
        change(path, QStringList() << "b.gpg=new");
        {
            // Also after a restart
            Git git(data.path());
            setUpGit(git, data.path());
            QTRY_VERIFY(git.unsynced());
            QVERIFY(!call(engine, [&](QJSValue cb) { git.sync(cb); }).value("ok").toBool());
            QVERIFY(git.unsynced());
            // The password was forgotten: nothing is sent
            git.setAuthMode(QStringLiteral("password"));
            const QVariantMap r = call(engine, [&](QJSValue cb) { git.syncLater(cb); });
            QVERIFY2(r.value("error").toString().contains("password"), qPrintable(r.value("error").toString()));
            git.setAuthMode(QStringLiteral("none"));
            call(engine, [&](QJSValue cb) { git.setRemoteUrl(remote, cb); });
            QVERIFY(call(engine, [&](QJSValue cb) { git.sync(cb); }).value("ok").toBool());
            QVERIFY(!git.unsynced());
        }
        // No remote, nothing to sync
        run(path, QStringList() << "remote" << "remove" << "origin");
        Git git(data.path());
        setUpGit(git, data.path());
        QTRY_VERIFY(!git.busy());
        QVERIFY(!git.unsynced());
    }

    // A rebase or merge in a terminal, with its conflict solved: a sync must
    // not commit, finish or abort it
    void syncDuringOther()
    {
        for (bool rebase : { true, false }) {
            QTemporaryDir data;
            QJSEngine engine;
            JsCallback::setEngine(&engine);
            const QString path = data.filePath("store");
            makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
            changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
            change(path, QStringList() << "a.gpg=phone");
            run(path, QStringList() << "-c" << "user.name=T" << "-c" << "user.email=t@example.com" << "pull" << "-q"
                                    << (rebase ? "--rebase" : "--no-rebase"));
            write(path, QStringList() << "a.gpg=solved");
            run(path, QStringList() << "add" << "a.gpg");
            Git git(data.path());
            setUpGit(git, data.path());
            // Committing would conclude the merge
            if (rebase) {
                write(path, QStringList() << "c.gpg=new");
                call(engine, [&](QJSValue cb) { commit(git, QStringList() << "c.gpg", cb); });
            }
            const QStringList before = files(path);
            const QString head = run(path, QStringList() << "rev-parse" << "HEAD");
            const QString server = run(data.filePath("remote.git"), QStringList() << "rev-parse" << "HEAD");
            const QString state = path + (rebase ? "/.git/rebase-merge" : "/.git/MERGE_HEAD");
            for (const QString &operation : { QStringLiteral("sync"), QStringLiteral("pull"), QStringLiteral("push"),
                                              QStringLiteral("commit") }) {
                const QVariantMap r = call(engine, [&](QJSValue cb) {
                    if (operation == "sync")
                        git.sync(cb);
                    else if (operation == "pull")
                        git.pull(cb);
                    else if (operation == "push")
                        git.push(cb);
                    else
                        git.commitChanges(cb);
                });
                QVERIFY2(!r.value("ok").toBool(), qPrintable(operation));
                QCOMPARE(files(path), before);
                QCOMPARE(run(path, QStringList() << "rev-parse" << "HEAD"), head);
                QCOMPARE(run(data.filePath("remote.git"), QStringList() << "rev-parse" << "HEAD"), server);
                QVERIFY(QFileInfo::exists(state));
            }
        }
    }

    void authorKnown_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("email");
        QTest::addColumn<bool>("configured");
        QTest::addColumn<bool>("known");
        const QString email = QStringLiteral("test@example.com");
        QTest::newRow("nothing") << QString() << QString() << false << false;
        QTest::newRow("name only") << "Test" << QString() << false << false;
        QTest::newRow("email only") << QString() << email << false << false;
        QTest::newRow("both") << "Test" << email << false << true;
        QTest::newRow("a name git refuses") << "," << email << false << false;
        QTest::newRow("in the repository") << QString() << QString() << true << true;
    }

    // Says the same as a commit
    void authorKnown()
    {
        QFETCH(QString, name);
        QFETCH(QString, email);
        QFETCH(bool, configured);
        QFETCH(bool, known);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K");
        // One git would guess, like the one from the phone's name
        qputenv("EMAIL", "guessed@example.com");
        Git git(data.path());
        git.setStorePath(data.filePath("none"));
        QTRY_VERIFY(!git.authorKnown());
        if (configured) {
            run(path, QStringList() << "config" << "user.name" << "Test");
            run(path, QStringList() << "config" << "user.email" << "test@example.com");
        }
        git.setAuthorName(name);
        git.setAuthorEmail(email);
        git.setStorePath(path);
        write(path, QStringList() << "a.gpg=new");
        const QVariantMap r = call(engine, [&](QJSValue cb) { commit(git, QStringList() << "a.gpg", cb); });
        qunsetenv("EMAIL");
        QVERIFY(r.value("ok").toBool());
        QCOMPARE(!r.contains("gitError"), known);
        QTRY_COMPARE(git.authorKnown(), known);
    }

    void commitChanges()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K");
        Git git(data.path());
        git.setStorePath(path);
        write(path, QStringList() << "a.gpg=new");
        QVariantMap r = call(engine, [&](QJSValue cb) { commit(git, QStringList() << "a.gpg", cb); });
        QVERIFY2(r.value("gitError").toString().contains("Set the git author"),
                 qPrintable(r.value("gitError").toString()));
        setUpGit(git, data.path());
        // The second time there is nothing to commit
        for (int i = 0; i < 2; ++i) {
            r = call(engine, [&](QJSValue cb) { git.commitChanges(cb); });
            QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
            QVERIFY(isSettled(path));
            QCOMPARE(run(path, QStringList() << "log" << "--format=%s"),
                     QStringLiteral("Save uncommitted changes\nchange"));
        }
    }

    void pullWithoutAuthor_data()
    {
        QTest::addColumn<bool>("conflict");
        QTest::newRow("no conflict") << false;
        QTest::newRow("conflict") << true;
    }

    void pullWithoutAuthor()
    {
        QFETCH(bool, conflict);
        for (bool rebase : { true, false }) {
            QTemporaryDir data;
            QJSEngine engine;
            JsCallback::setEngine(&engine);
            const QString path = data.filePath("store");
            makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
            changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
            change(path, QStringList() << (conflict ? "a.gpg=phone" : "b.gpg=phone"));
            const QStringList before = files(path);
            Git git(data.path());
            setUpGit(git, data.path());
            git.setAuthorName(QString());
            git.setAuthorEmail(QString());
            git.setRebaseOnPull(rebase);
            const QVariantMap r = call(engine, [&](QJSValue cb) { git.pull(cb); });
            QVERIFY(r.contains("ok") && !r.value("ok").toBool());
            QVERIFY2(r.value("error").toString().startsWith("Set the git author"),
                     qPrintable(r.value("error").toString()));
            QVERIFY(isSettled(path));
            QCOMPARE(files(path), before);
        }
    }

    // The app is closed with changes waiting, and with a server that is silent
    void finish()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
        makeServerSlow(data.path(), 20);
        {
            Git git(data.path());
            setUpGit(git, data.path());
            git.sync(QJSValue());
            QTRY_VERIFY(!git.busy());
            write(path, QStringList() << "c.gpg=new" << "d.gpg=new");
            commit(git, QStringList() << "c.gpg", QJSValue());
            commit(git, QStringList() << "d.gpg", QJSValue());
            QElapsedTimer timer;
            timer.start();
            git.finish();
            QVERIFY2(timer.elapsed() < 5000, qPrintable(QString::number(timer.elapsed())));
            QVERIFY(!git.busy());
        }
        QVERIFY(isSettled(path));
        QCOMPARE(run(path, QStringList() << "rev-list" << "--count" << "HEAD"), QStringLiteral("3"));
        QVERIFY(!QFileInfo::exists(path + "/.git/password-store-app"));
    }

    void versions()
    {
        QTemporaryDir data;
        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        PassStore store(data.filePath("store"), &pgp, &git);
        const QString t1 = QStringLiteral("-conflict-20260101-000000");
        const QString t2 = QStringLiteral("-conflict-20260102-000000");
        write(data.filePath("store"), QStringList() << "a.gpg=1" << "a" + t1 + ".gpg=2" << "a" + t1 + t2 + ".gpg=3"
              << "a" + t2 + ".gpg>/etc/hostname" << "ab" + t1 + ".gpg=no entry" << "a-conflict-1.gpg=other name"
              << "f[1]/b c.gpg=1" << "f[1]/b c" + t1 + ".gpg=2" << "f[1]/b.gpg=1" << "lone" + t1 + ".gpg=1"
              << "lone" + t1 + t2 + ".gpg=2" << "link.gpg>/etc/hostname" << "link" + t1 + ".gpg=1");
        store.refresh();
        QCOMPARE(store.conflicted(), QStringList() << "a" << "f[1]/b c" << "lone" + t1);

        const auto paths = [&](const QString &path) {
            QStringList list;
            for (const QVariant &version : store.versions(path))
                list << version.toMap().value("path").toString();
            return list;
        };
        const QStringList all = QStringList() << "a" << "a" + t1 << "a" + t1 + t2;
        for (const QString &version : all)
            QCOMPARE(paths(version), all);
        QCOMPARE(paths("f[1]/b c" + t1), QStringList() << "f[1]/b c" << "f[1]/b c" + t1);
        QCOMPARE(paths("f[1]/b"), QStringList() << "f[1]/b");
        // Without the entry, a copy is an entry of its own
        for (const QString &path : { QStringLiteral("ab"), "ab" + t1, QStringLiteral("link"), "link" + t1 })
            QCOMPARE(paths(path), QStringList() << path);
        // git hash-object of "1"
        QCOMPARE(store.versions("a").first().toMap().value("blob").toString(),
                 QStringLiteral("56a6051ca2b02b04ef92d5150c9ef600403cb1de"));
    }

    void chooseVersion_data()
    {
        QTest::addColumn<int>("chosen");
        QTest::addColumn<QString>("content");
        QTest::addColumn<bool>("pushFails");
        QTest::newRow("the entry") << 0 << "a.gpg=server" << false;
        QTest::newRow("a copy") << 1 << "a.gpg=phone" << false;
        QTest::newRow("another copy") << 2 << "a.gpg=older" << false;
        QTest::newRow("a copy, and the push fails first") << 1 << "a.gpg=phone" << true;
    }

    void chooseVersion()
    {
        QFETCH(int, chosen);
        QFETCH(QString, content);
        QFETCH(bool, pushFails);
        for (bool rebase : { true, false }) {
            QTemporaryDir data;
            QJSEngine engine;
            JsCallback::setEngine(&engine);
            const QString path = data.filePath("store");
            makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base");
            Pgp pgp(data.filePath("keys"));
            Git git(data.path());
            PassStore store(path, &pgp, &git);
            setUpGit(git, data.path());
            git.setRebaseOnPull(rebase);
            changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
            change(path, QStringList() << "a.gpg=phone");
            QVERIFY(call(engine, [&](QJSValue cb) { git.sync(cb); }).value("ok").toBool());
            // Not committed, as after a commit that failed
            write(path, QStringList() << "a-conflict-99990101-000000.gpg=older");
            const QVariantList versions = store.versions("a");
            QCOMPARE(versions.size(), 3);

            const int commits = run(path, QStringList() << "rev-list" << "--count" << "HEAD").toInt();
            const QString version = versions.at(chosen).toMap().value("path").toString();
            QVariantMap r = call(engine, [&](QJSValue cb) { store.chooseVersion(version, versions, cb); });
            QVERIFY2(r.value("ok").toBool() && !r.contains("gitError"), qPrintable(r.value("error").toString()));
            const QStringList expected = QStringList() << ".gpg-id=K" << content;
            QCOMPARE(files(path), expected);
            QVERIFY(store.conflicted().isEmpty());
            QVERIFY(isSettled(path));
            // One for the uncommitted copy, one for the choice, and all
            // versions are in the history
            QCOMPARE(run(path, QStringList() << "rev-list" << "--count" << "HEAD").toInt(), commits + 2);
            for (const QVariant &v : versions) {
                QVERIFY(!run(path, QStringList() << "log" << "--format=%H" << "--find-object="
                                   + v.toMap().value("blob").toString()).isEmpty());
            }

            // Another entry changes on the server before the choice is there
            if (pushFails) {
                run(path, QStringList() << "remote" << "set-url" << "--push" << "origin" << data.filePath("missing"));
                QVERIFY(!call(engine, [&](QJSValue cb) { git.sync(cb); }).value("ok").toBool());
                run(path, QStringList() << "remote" << "set-url" << "--push" << "origin" << data.filePath("remote.git"));
            }
            changeOnLaptop(data.path(), QStringList() << "b.gpg=new");
            r = call(engine, [&](QJSValue cb) { git.sync(cb); });
            QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
            run(data.filePath("laptop"), QStringList() << "pull" << "-q");
            QCOMPARE(files(path), expected + (QStringList() << "b.gpg=new"));
            QCOMPARE(files(data.filePath("laptop")), files(path));
        }
    }

    // With all versions committed, the choice is one commit of its own
    void chooseVersionOnly()
    {
        for (bool otherChanged : { false, true }) {
            QTemporaryDir data;
            QJSEngine engine;
            JsCallback::setEngine(&engine);
            const QString path = data.filePath("store");
            const QString copy = QStringLiteral("a-conflict-20260101-000000");
            makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=server" << copy + ".gpg=phone" << "b.gpg=base");
            Pgp pgp(data.filePath("keys"));
            Git git(data.path());
            PassStore store(path, &pgp, &git);
            setUpGit(git, data.path());
            if (otherChanged)
                write(path, QStringList() << "b.gpg=not committed");
            const QVariantMap r = call(engine, [&](QJSValue cb) { store.chooseVersion(copy, store.versions("a"), cb); });
            QVERIFY2(r.value("ok").toBool() && !r.contains("gitError"), qPrintable(r.value("error").toString()));
            QCOMPARE(files(path), QStringList() << ".gpg-id=K" << "a.gpg=phone"
                                                << (otherChanged ? "b.gpg=not committed" : "b.gpg=base"));
            QCOMPARE(run(path, QStringList() << "rev-list" << "--count" << "HEAD"), QStringLiteral("2"));
            QCOMPARE(run(path, QStringList() << "status" << "--porcelain"),
                     otherChanged ? QStringLiteral("M b.gpg") : QString());
        }
    }

    // The files are as they were
    void chooseVersionRefused_data()
    {
        QTest::addColumn<QStringList>("changes");
        QTest::addColumn<QString>("chosen");
        QTest::addColumn<bool>("author");
        QTest::addColumn<QString>("error");
        const QString copy = QStringLiteral("a-conflict-20260101-000000");
        const QString changed = QStringLiteral("have changed");
        QTest::newRow("entry changed") << (QStringList() << "a.gpg=new") << copy << true << changed;
        QTest::newRow("copy changed") << (QStringList() << copy + ".gpg=new") << "a" << true << changed;
        QTest::newRow("copy gone") << (QStringList() << "-" + copy + ".gpg") << copy << true << changed;
        QTest::newRow("entry gone") << (QStringList() << "-a.gpg") << copy << true << changed;
        QTest::newRow("copy added") << (QStringList() << "a-conflict-20260102-000000.gpg=new") << copy << true
                                      << changed;
        QTest::newRow("copy is a link now") << (QStringList() << copy + ".gpg>/etc/hostname") << copy << true << changed;
        QTest::newRow("not a version") << QStringList() << "b" << true << "is not a version";
        QTest::newRow("no author to commit with") << (QStringList() << "a.gpg=server") << copy << false
                                                  << "Set the git author";
    }

    void chooseVersionRefused()
    {
        QFETCH(QStringList, changes);
        QFETCH(QString, chosen);
        QFETCH(bool, author);
        QFETCH(QString, error);
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=base");
        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        setUpGit(git, data.path());
        change(path, QStringList() << "a-conflict-20260101-000000.gpg=phone");
        if (!author) {
            git.setAuthorName(QString());
            git.setAuthorEmail(QString());
            write(path, changes);
        }
        const QVariantList versions = store.versions("a");
        if (author)
            write(path, changes);
        const QStringList before = files(path);
        const QVariantMap r = call(engine, [&](QJSValue cb) { store.chooseVersion(chosen, versions, cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY2(r.value("error").toString().contains(error), qPrintable(r.value("error").toString()));
        QCOMPARE(files(path), before);
    }

    // A pull that conflicts would undo a choice made while it runs
    void chooseVersionDuringSync()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=base" << "b.gpg=base"
                                              << "b-conflict-20260101-000000.gpg=copy");
        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        setUpGit(git, data.path());
        changeOnLaptop(data.path(), QStringList() << "a.gpg=server");
        change(path, QStringList() << "a.gpg=phone");
        engine.globalObject().setProperty("results", engine.newArray());
        const QJSValue collect = engine.evaluate("(function(r) { results.push(r); })");
        git.sync(collect);
        store.chooseVersion("b-conflict-20260101-000000", store.versions("b"), collect);
        QVERIFY(files(path).contains("b.gpg=base"));
        QTRY_COMPARE_WITH_TIMEOUT(engine.evaluate("results.length").toInt(), 2, 30000);
        QVERIFY(engine.evaluate("results[0].ok && results[1].ok && !results[1].gitError").toBool());
        QCOMPARE(files(path), QStringList() << ".gpg-id=K" << "a-conflict-TIME.gpg=phone" << "a.gpg=server"
                                            << "b.gpg=copy");
        QVERIFY(isSettled(path));
    }

    // Two devices choose differently: the copy wins
    void chooseVersionTwice()
    {
        for (bool rebase : { true, false }) {
            QTemporaryDir data;
            QJSEngine engine;
            JsCallback::setEngine(&engine);
            const QString path = data.filePath("store");
            const QString copy = QStringLiteral("a-conflict-20260101-000000");
            makeStores(data.path(), QStringList() << ".gpg-id=K" << "a.gpg=server" << copy + ".gpg=phone");
            Pgp pgp(data.filePath("keys"));
            Git git(data.path());
            PassStore store(path, &pgp, &git);
            setUpGit(git, data.path());
            git.setRebaseOnPull(rebase);
            changeOnLaptop(data.path(), QStringList() << "-" + copy + ".gpg" << "a.gpg=phone");
            QVERIFY(call(engine, [&](QJSValue cb) { store.chooseVersion("a", store.versions("a"), cb); })
                    .value("ok").toBool());
            const QVariantMap r = call(engine, [&](QJSValue cb) { git.sync(cb); });
            QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
            QCOMPARE(files(path), QStringList() << ".gpg-id=K" << "a.gpg=phone");
            QVERIFY(isSettled(path));
        }
    }

    void firstCommitted()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << "x/a.gpg=base");
        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        PassStore store(path, &pgp, &git);
        setUpGit(git, data.path());
        const QStringList test = QStringList() << "-c" << "user.name=Test" << "-c" << "user.email=test@example.com";
        write(path, QStringList() << "x/a.gpg=new");
        run(path, test + (QStringList() << "commit" << "-q" << "-a" << "-m" << "edit" << "--date=1700000000 +0000"));
        run(path, QStringList() << "mv" << "x" << "y");
        run(path, test + (QStringList() << "commit" << "-q" << "-m" << "move" << "--date=1710000000 +0000"));
        const QString blob = store.versions("y/a").first().toMap().value("blob").toString();
        QVariantMap r = call(engine, [&](QJSValue cb) { git.firstCommitted(blob, cb); });
        QCOMPARE(r.value("time").toDateTime().toMSecsSinceEpoch(), qint64(1700000000000));
        r = call(engine, [&](QJSValue cb) { git.firstCommitted(QString(40, '1'), cb); });
        QVERIFY(!r.contains("time"));
    }

    // A .gpg-id names keys by a user ID, a fingerprint or a key ID
    void keysOfRecipients()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        Pgp pgp(data.filePath("keys"));
        QVariantMap r = call(engine, [&](QJSValue cb) { pgp.generateKey("Me <me@example.com>", "", cb); });
        const QString mine = r.value("fingerprint").toString();
        r = call(engine, [&](QJSValue cb) { pgp.generateKey("Team <team@example.com>", "", cb); });
        const QString team = r.value("fingerprint").toString();

        const QStringList unknown = QStringList() << "laptop@example.com" << QString(40, 'A');
        const QStringList me = QStringList() << "me@example.com" << mine << "0x" + mine.right(8).toLower() << mine.right(16)
                                             << mine.left(20) + " " + mine.mid(20);
        r = call(engine, [&](QJSValue cb) { pgp.listKeys(unknown + me, cb); });
        QCOMPARE(r.value("unknown").toStringList(), unknown);
        const QVariantList keys = r.value("keys").toList();
        QCOMPARE(keys.size(), 2);
        for (const QVariant &key : keys) {
            const bool isTeam = key.toMap().value("fingerprint").toString() == team;
            QCOMPARE(key.toMap().value("recipients").toStringList(), isTeam ? QStringList() : me);
        }
    }

    void moveReencrypts()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        Pgp pgp(data.filePath("keys"));
        Git git(data.path());
        PassStore store(data.filePath("store"), &pgp, &git);

        QVariantMap r = call(engine, [&](QJSValue cb) { pgp.generateKey("Me <me@example.com>", "", cb); });
        const QString mine = r.value("fingerprint").toString();
        r = call(engine, [&](QJSValue cb) { pgp.generateKey("Team <team@example.com>", "", cb); });
        const QString team = r.value("fingerprint").toString();
        // .gpg-id may name keys by short id or by fingerprint in groups
        QString grouped;
        for (int i = 0; i < team.length(); i += 4)
            grouped += team.mid(i, 4) + (i + 4 < team.length() ? " " : "");
        call(engine, [&](QJSValue cb) { store.init("", QStringList() << "0x" + mine.right(8), cb); });
        call(engine, [&](QJSValue cb) { store.init("team", QStringList() << grouped, cb); });
        QCOMPARE(store.recipients("team/x"), QStringList() << grouped);

        r = call(engine, [&](QJSValue cb) { store.save("team/x", "shared\n", "", "", cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        r = call(engine, [&](QJSValue cb) { store.save("team/y", "also shared\n", "", "", cb); });

        // The folder takes its .gpg-id along, nothing to re-encrypt
        QFile y(data.filePath("store/team/y.gpg"));
        QVERIFY(y.open(QIODevice::ReadOnly));
        const QByteArray before = y.readAll();
        y.close();
        r = call(engine, [&](QJSValue cb) { store.move("team", "groups/team", "", cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QFile movedY(data.filePath("store/groups/team/y.gpg"));
        QVERIFY(movedY.open(QIODevice::ReadOnly));
        QCOMPARE(movedY.readAll(), before);

        // Out of the team folder, x is re-encrypted for my key only
        r = call(engine, [&](QJSValue cb) { store.move("groups/team/x", "x", "", cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QVERIFY(store.exists("x"));
        QVERIFY(!QFile::exists(data.filePath("store/x.gpg.reencrypt")));
        r = call(engine, [&](QJSValue cb) { pgp.removeKey(team, cb); });
        r = call(engine, [&](QJSValue cb) { store.decrypt("x", cb); });
        QVERIFY2(r.value("ok").toBool(), qPrintable(r.value("error").toString()));
        QCOMPARE(r.value("text").toString(), QStringLiteral("shared\n"));
        r = call(engine, [&](QJSValue cb) { store.decrypt("groups/team/y", cb); });
        QVERIFY(!r.value("ok").toBool());

        // Without the team key, moving y back can't re-encrypt, so nothing moves
        r = call(engine, [&](QJSValue cb) { store.move("groups/team/y", "y", "", cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY(store.exists("groups/team/y"));
        QVERIFY(!store.exists("y"));
    }

    void qrCodes()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("qrencode")).isEmpty())
            QSKIP("qrencode not installed");
        const QString uri = QStringLiteral("otpauth://totp/Example:alex@example.com?secret=JBSWY3DPEHPK3PXP&issuer=Example");
        const QString path = m_data.filePath("qr.png");
        QProcess::execute(QStringLiteral("qrencode"), QStringList() << "-s" << "6" << "-o" << path << uri);
        const QImage code(path);
        QVERIFY(!code.isNull());
        QCOMPARE(QrScanner::decode(code), QStringList() << uri);

        // Like a camera frame: turned, smaller, off centre on a grey background
        QImage frame(1080, 1920, QImage::Format_RGB32);
        frame.fill(QColor(90, 90, 90));
        QPainter painter(&frame);
        painter.translate(400, 900);
        painter.rotate(17);
        painter.drawImage(QRect(0, 0, 420, 420), code);
        painter.end();
        QCOMPARE(QrScanner::decode(frame), QStringList() << uri);

        QCOMPARE(QrScanner::decode(QImage(200, 200, QImage::Format_RGB32)), QStringList());
    }

    // Accepts connections and never answers
    void silentServer()
    {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        Git git(data.path());
        setUpGit(git, data.path());
        const QVariantMap r = call(engine, [&](QJSValue cb) {
            git.clone(QStringLiteral("ssh://test@127.0.0.1:%1/store").arg(server.serverPort()), cb);
        });
        QVERIFY(r.contains("ok"));
        QVERIFY(!r.value("ok").toBool());
        QVERIFY2(r.value("error").toString().contains("timed out"), qPrintable(r.value("error").toString()));
    }

    void cloneError()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        Git git(data.path());
        setUpGit(git, data.path());
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const QString url = QStringLiteral("http://127.0.0.1:%1/store").arg(server.serverPort());
        server.close();
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.clone(url, cb); });
        QVERIFY(r.contains("ok") && !r.value("ok").toBool());
        QVERIFY2(r.value("error").toString().startsWith("fatal: unable to access"),
                 qPrintable(r.value("error").toString()));
    }

    void silentError()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        makeStores(data.path(), QStringList() << ".gpg-id=K");
        const QString path = data.filePath("store");
        makeScript(path + "/.git/hooks/pre-commit", "exit 1");
        Git git(data.path());
        setUpGit(git, data.path());
        write(path, QStringList() << "a.gpg=new");
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.commitChanges(cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY(!r.value("error").toString().isEmpty());
    }

    void cloneNotEmpty()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        write(data.path(), QStringList() << "store/file=x");
        Git git(data.path());
        git.setStorePath(data.filePath("store"));
        engine.globalObject().setProperty("error", "");
        git.clone("unused", engine.evaluate("(function(r) { error = r.error })"));
        const auto error = [&engine]() { return engine.globalObject().property("error").toString(); };
        QCOMPARE(error(), QString());
        QTRY_VERIFY(error().contains("is not empty"));
    }

    // Its first line is all the first page shows
    void pushError()
    {
        QTemporaryDir data;
        QJSEngine engine;
        JsCallback::setEngine(&engine);
        const QString path = data.filePath("store");
        makeStores(data.path(), QStringList() << ".gpg-id=K");
        makeScript(data.filePath("remote.git/hooks/pre-receive"), "exit 1");
        Git git(data.path());
        git.setStorePath(path);
        setUpGit(git, data.path());
        change(path, QStringList() << "a.gpg=new");
        const QVariantMap r = call(engine, [&](QJSValue cb) { git.push(cb); });
        QVERIFY(!r.value("ok").toBool());
        QVERIFY2(r.value("error").toString().section('\n', 0, 0).contains("pre-receive hook declined"),
                 qPrintable(r.value("error").toString()));
    }

    // Not the same as no keys
    void unreadableKeys()
    {
        QTemporaryDir data;
        write(data.path(), QStringList() << "pubring.gpg=garbage");
        Pgp pgp(data.path());
        QSignalSpy spy(&pgp, SIGNAL(keysChanged()));
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(pgp.secretKeyCount(), -1);
    }

    void askPassHost()
    {
        qputenv("PASSWORD_STORE_ASKPASS", "1");
        qunsetenv("PASSWORD_STORE_SSH");
        qputenv("PASSWORD_STORE_GIT_HOST", "example.com");
        qputenv("PASSWORD_STORE_GIT_PASSWORD", "secret");
        const auto ask = [](const char *prompt) {
            char *argv[] = { const_cast<char *>("password-store"), const_cast<char *>(prompt), nullptr };
            return Git::runHelper(2, argv);
        };
        QCOMPARE(ask("Password for 'https://me@example.com': "), 0);
        QCOMPARE(ask("me@example.com's password: "), 0);
        QCOMPARE(ask("Password for 'https://me@evil.com': "), 1);
        QCOMPARE(ask("Are you sure you want to continue connecting (example.com)?"), 1);
        qunsetenv("PASSWORD_STORE_GIT_HOST");
        QCOMPARE(ask("Password for 'https://me@example.com': "), 1);
        qunsetenv("PASSWORD_STORE_ASKPASS");
        qunsetenv("PASSWORD_STORE_GIT_PASSWORD");
    }
};

int main(int argc, char *argv[])
{
    // git runs this binary as its ssh, as it does the app
    const int helper = Git::runHelper(argc, argv);
    if (helper >= 0)
        return helper;
    // Without the author of who runs the tests
    qputenv("GIT_CONFIG_GLOBAL", "/dev/null");
    qputenv("GIT_CONFIG_NOSYSTEM", "1");
    qunsetenv("EMAIL");
    QCoreApplication app(argc, argv);
    CoreTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_core.moc"
