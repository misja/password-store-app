import QtQuick 2.0
import Sailfish.Silica 1.0
import "pages"
import "components"

ApplicationWindow {
    id: app

    property Item rootPage
    // The last opened one-time code for the cover, kept in memory only
    property var coverOtp: null

    // Splits a code in two halves for reading it out
    function formatCode(code, steam) {
        if (code.length < 6 || steam)
            return code
        var half = Math.floor(code.length / 2)
        return code.substring(0, half) + " " + code.substring(half)
    }

    // From the cover: the list with the search field focused, unless an
    // edit is open, which would be lost
    function search() {
        app.activate()
        if (!rootPage || pageStack.find(function(p) { return p.canAccept !== undefined }))
            return
        pageStack.pop(rootPage, PageStackAction.Immediate)
        rootPage.requestSearch()
    }

    function notify(text) {
        // Errors take longer to read
        Notices.show(text, text.length > 40 ? Notice.Long : Notice.Short, Notice.Bottom)
    }

    function copy(text, label) {
        clipboard.copy(text, label, appSettings.showTime)
        notify(appSettings.showTime > 0
               ? qsTr("%1 copied, clears in %n s", "", appSettings.showTime).arg(label)
               : qsTr("%1 copied").arg(label))
    }

    function isAlive(page) {
        return !!page && pageStack.find(function(p) { return p === page }) !== null
    }

    // Asks for the key passphrase a result said is needed, then runs retry,
    // or cancel if the user gives up
    function askPassphrase(result, retry, cancel) {
        pageStack.completeAnimation()
        var dialog = pageStack.push(Qt.resolvedUrl("pages/PassphraseDialog.qml"), {
            keyName: result.keyName,
            errorText: result.error
        })
        dialog.accepted.connect(function() {
            pgp.setPassphrase(dialog.passphrase)
            retry()
        })
        if (cancel)
            dialog.rejected.connect(cancel)
    }

    // Decrypts path, asking for the key passphrase as often as needed.
    // callback gets the store result, with cancelled set when the user gave
    // up. Nothing happens once owner, the page asking, has gone.
    function decrypt(path, callback, owner) {
        store.decrypt(path, function(result) {
            if (owner && !isAlive(owner))
                return
            if (!result.needPassphrase) {
                callback(result)
                return
            }
            askPassphrase(result, function() { decrypt(path, callback, owner) }, function() {
                callback({ ok: false, cancelled: true, error: "" })
            })
        })
    }

    // dialog is the password dialog if it is opening already
    function withGitPassword(action, dialog) {
        if (!git.needsPassword) {
            action()
            return
        }
        if (!dialog) {
            pageStack.completeAnimation()
            dialog = pageStack.push(Qt.resolvedUrl("pages/GitPasswordDialog.qml"))
        }
        dialog.accepted.connect(function() {
            git.setPassword(dialog.password)
            action()
        })
    }

    function withAuthor(action) {
        if (git.authorKnown)
            action()
        else
            pageStack.push(Qt.resolvedUrl("pages/AuthorDialog.qml")).accepted.connect(action)
    }

    function gitError(error) {
        if (error.indexOf("Permission denied (publickey") >= 0)
            return qsTr("The server didn't accept the SSH key. Add its public key to your account, see Settings, Git server.")
        if (error.indexOf("Host key verification failed") >= 0)
            return qsTr("The server's host key has changed: %1").arg(error)
        return error
    }

    // The one-time code setup among texts read from QR codes: uri, or a
    // message saying why there is none
    function otpFromQr(texts) {
        var message = qsTr("No QR code found")
        for (var i = 0; i < texts.length; ++i) {
            var text = texts[i]
            if (text.indexOf("otpauth://totp/") === 0)
                return { uri: text, message: "" }
            if (text.indexOf("otpauth://hotp/") === 0)
                message = qsTr("Counter based one-time codes (HOTP) aren't supported")
            else if (text.indexOf("otpauth-migration://") === 0)
                message = qsTr("Authenticator app exports aren't supported, scan the code the site shows")
            else
                message = qsTr("Not a one-time code: %1").arg(text.length > 60 ? text.substring(0, 60) + "\u2026" : text)
        }
        return { uri: "", message: message }
    }

    // What a pull did about conflicting entries, empty if there were none.
    // Short, a notice has one line
    function conflictText(result) {
        function names(entries) {
            return entries.length === 1 ? entries[0] : qsTr("%n entries", "", entries.length)
        }
        if (result.keptBoth && result.keptBoth.length > 0)
            return qsTr("Several versions of %1").arg(names(result.keptBoth))
        if (result.notDeleted && result.notDeleted.length > 0)
            return qsTr("Changed, so not deleted: %1").arg(names(result.notDeleted))
        return ""
    }

    // The server refused the user, or a password was missing
    function loginRefused(error) {
        return /Permission denied|Authentication failed|could not read (Username|Password)/.test(error)
    }

    // What to show of a git result, empty if it worked. Asks for a refused
    // password again.
    function gitFailure(result) {
        if (result.ok)
            return ""
        if (git.authMode === "password" && loginRefused(result.error))
            git.forgetPassword()
        return gitError(result.error)
    }

    function gitResult(doneText) {
        return function(result) {
            var conflicts = conflictText(result)
            var error = gitFailure(result)
            if (conflicts.length > 0)
                notify(conflicts)
            if (!result.ok)
                notify(error)
            else if (conflicts.length === 0)
                notify(doneText)
        }
    }

    // The address stays until a clone works, and why the last one didn't
    property string cloneUrl
    property string cloneError
    property bool cloning

    function clone(url, passwordDialog) {
        cloneUrl = url
        cloneError = ""
        withGitPassword(function() {
            cloning = true
            git.clone(url, function(result) {
                cloning = false
                if (!result.ok) {
                    cloneError = gitFailure(result)
                    pageStack.completeAnimation()
                    if (pageStack.currentPage === rootPage)
                        pageStack.push(Qt.resolvedUrl("pages/CloneDialog.qml"))
                    else
                        notify(qsTr("Cloning failed"))
                    return
                }
                cloneUrl = ""
                notify(qsTr("Cloned"))
            })
        }, passwordDialog)
    }

    property bool deleting

    function deleteStore() {
        deleting = true
        coverOtp = null
        store.deleteStore(function(result) {
            deleting = false
            if (result.ok) {
                setSyncTarget()
                cloneUrl = ""
                cloneError = ""
            }
            notify(result.error || qsTr("Store deleted"))
        })
    }

    // Why the last sync, pull or push failed, empty if it didn't
    property string syncError

    // Counts the stores and servers, a result of an earlier one says nothing
    // about this one
    property int syncTarget

    function setSyncTarget() {
        syncTarget += 1
        syncError = ""
    }

    function syncResult(doneText) {
        var target = syncTarget
        return function(result) {
            if (target === syncTarget)
                syncError = result.ok ? "" : gitError(result.error)
            gitResult(doneText)(result)
        }
    }

    function sync() {
        // The cover's button can't be disabled
        if (!git.syncing && !deleting)
            startSync()
    }

    function startSync() {
        withGitPassword(function() {
            git.sync(syncResult(qsTr("Synced")))
        })
    }

    // page is where the user changed it
    function setServer(url, page) {
        if (url === git.remoteUrl)
            return
        // How to log in may not be set up yet
        var first = git.remoteUrl.length === 0
        git.setRemoteUrl(url, function(result) {
            if (!result.ok || first) {
                notify(result.error || qsTr("Address saved"))
                return
            }
            // Asks for a password only where the user is still busy with the
            // server, the first page asks for it too
            if (git.needsPassword) {
                pageStack.completeAnimation()
                if (pageStack.currentPage !== page)
                    return
            }
            // Shows whether the store can go to that server. Not sync(),
            // git.syncing is still true here.
            startSync()
        })
    }

    // After a change. The first page shows what stays behind, so this only
    // speaks up if there is something for the user to do.
    function autoSync() {
        if (git.remoteUrl.length === 0 || git.needsPassword)
            return
        var target = syncTarget
        git.syncLater(function(result) {
            var before = syncError
            var refused = !result.ok && loginRefused(result.error)
            var error = gitFailure(result)
            if (target === syncTarget)
                syncError = error
            if (conflictText(result).length > 0)
                notify(conflictText(result))
            else if (syncError !== before
                     && (refused || result.unsolved || /Host key verification failed/.test(result.error || "")))
                notify(syncError)
        })
    }

    function pull() {
        withGitPassword(function() { git.pull(syncResult(qsTr("Pulled"))) })
    }

    function push() {
        withGitPassword(function() { git.push(syncResult(qsTr("Pushed"))) })
    }

    // Reports a finished store change and syncs it. The change is done even
    // if git failed.
    function storeResult(doneText) {
        return function(result) {
            if (!result.ok)
                notify(result.error)
            else if (result.gitError)
                notify(qsTr("Saved, but not committed: %1").arg(result.gitError))
            else if (conflictText(result))
                notify(conflictText(result))
            else if (doneText)
                notify(doneText)
            if (result.ok && !result.gitError)
                autoSync()
        }
    }

    // These aren't in the pages that ask, which close while a change waits for
    // git. entryPage, if there is one, must not show or edit the old content.

    // edit has path, content, originalPath and its blob, and dir for a new entry
    function save(edit, entryPage) {
        if (isAlive(entryPage))
            entryPage.clear()
        store.save(edit.path, edit.content, edit.originalPath, edit.blob, function(result) {
            if (!result.ok) {
                notify(result.error)
                // Give the edits back instead of losing them
                pageStack.completeAnimation()
                pageStack.push(Qt.resolvedUrl("pages/EditDialog.qml"), {
                    path: edit.originalPath,
                    dir: edit.dir,
                    content: edit.content,
                    blob: edit.blob,
                    entryPage: entryPage,
                    initialName: edit.path
                })
                // Now it waits until the user is back there
                if (isAlive(entryPage))
                    entryPage.reload(edit.originalPath)
                return
            }
            storeResult(edit.originalPath.length === 0 ? qsTr("Saved %1").arg(edit.path) : "")(result)
            if (!isAlive(entryPage))
                return
            // Both versions were kept, this page is the entry's
            if (result.path !== edit.path) {
                entryPage.reload(edit.path)
                return
            }
            entryPage.path = edit.path
            entryPage.show(edit.content, result.blob)
        })
    }

    function move(from, to, blob, entryPage) {
        if (isAlive(entryPage))
            entryPage.clear()
        store.move(from, to, blob, function(result) {
            // Re-encrypting for the new folder's keys needs them decrypted
            if (result.needPassphrase) {
                askPassphrase(result, function() { move(from, to, blob, entryPage) }, function() {
                    if (isAlive(entryPage))
                        entryPage.reload(from)
                })
                return
            }
            storeResult("")(result)
            if (isAlive(entryPage))
                entryPage.reload(result.ok ? to : from)
        })
    }

    function chooseVersion(path, versions, entryPage) {
        if (isAlive(entryPage))
            entryPage.clear()
        store.chooseVersion(path, versions, function(result) {
            storeResult("")(result)
            if (isAlive(entryPage))
                entryPage.reload(result.ok ? versions[0].path : entryPage.path)
        })
    }

    AppSettings {
        id: appSettings

        onOtpOnCoverChanged: {
            if (!otpOnCover)
                app.coverOtp = null
        }
    }

    // The code goes when the key is locked again
    Connections {
        target: pgp
        onHasPassphraseChanged: {
            if (!pgp.hasPassphrase)
                app.coverOtp = null
        }
    }

    Connections {
        target: git
        onStorePathChanged: app.setSyncTarget()
        onRemoteUrlChanged: app.setSyncTarget()
    }

    Binding { target: store; property: "rootPath"; value: appSettings.storePath }
    Binding { target: pgp; property: "passphraseTimeout"; value: appSettings.passphraseTimeout }
    Binding { target: git; property: "authMode"; value: appSettings.gitAuth }
    Binding { target: git; property: "username"; value: appSettings.gitUsername }
    Binding { target: git; property: "authorName"; value: appSettings.gitAuthorName }
    Binding { target: git; property: "authorEmail"; value: appSettings.gitAuthorEmail }
    Binding { target: git; property: "rebaseOnPull"; value: appSettings.rebaseOnPull }

    initialPage: Component { StorePage { } }
    cover: Qt.resolvedUrl("cover/CoverPage.qml")
    allowedOrientations: defaultAllowedOrientations
}
