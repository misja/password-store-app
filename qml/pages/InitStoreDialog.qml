import QtQuick 2.0
import Sailfish.Silica 1.0
import "../components"

// Writes the .gpg-id of a folder, like pass init
Dialog {
    id: dialog

    property string dir
    property var keys: []
    // Lines of the .gpg-id and fingerprints of other keys. Not the keys of the
    // lines, a line may mean another key once one is imported or deleted.
    property var selected: ({})
    // What to write, the lines the store has stay as they are
    readonly property var ids: current.filter(function(recipient) {
        return selected[recipient]
    }).concat(keys.filter(function(key) {
        return selected[key.fingerprint] && !key.recipients.some(function(recipient) { return selected[recipient] })
    }).map(function(key) { return key.fingerprint }))
    // Not a binding to git, which would take the fields away while closing
    property bool authorMissing
    readonly property var current: store.recipients(dir)

    function isSelected(key) {
        return key.recipients.concat(key.fingerprint).some(function(id) { return selected[id] })
    }

    function select(key, on) {
        // A new object, so bindings on selected update
        var copy = {}
        for (var id in selected)
            copy[id] = selected[id]
        delete copy[key.fingerprint]
        var own = key.recipients.length > 0 ? key.recipients : [key.fingerprint]
        own.forEach(function(id) { copy[id] = on })
        selected = copy
    }

    function loadKeys() {
        pgp.listKeys(current, function(result) {
            if (!result.ok) {
                app.notify(result.error)
                return
            }
            showKeys(result.keys.concat(result.unknown.map(function(recipient) {
                return { fingerprint: recipient, recipients: [recipient], unknown: true }
            })))
        })
    }

    // A new store most likely uses the only private key there is
    function showKeys(newKeys) {
        function isOwn(key) {
            return key.secret && key.usable
        }

        var own = newKeys.filter(isOwn)
        var isNew = own.length === 1 && !keys.some(function(key) {
            return key.fingerprint === own[0].fingerprint && isOwn(key)
        })
        keys = newKeys
        if (current.length === 0 && ids.length === 0 && isNew)
            select(own[0], true)
    }

    allowedOrientations: Orientation.All
    canAccept: ids.length > 0 && authorFields.complete

    onIdsChanged: {
        var own = keys.filter(function(key) { return key.secret && isSelected(key) })
        if (own.length === 1)
            authorFields.suggest(own[0].uid)
    }

    Component.onCompleted: {
        authorMissing = !git.authorKnown
        var lines = {}
        current.forEach(function(recipient) { lines[recipient] = true })
        selected = lines
        loadKeys()
    }

    onAccepted: {
        authorFields.save()
        var initGit = gitSwitch.visible && gitSwitch.checked
        store.init(dir, ids, function(result) {
            app.storeResult(qsTr("Store keys set"))(result)
            if (result.ok && initGit)
                git.init(app.gitResult(qsTr("Git repository created")))
        })
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width

            DialogHeader {
                title: qsTr("Keys for store")
                acceptText: qsTr("Save")
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                text: pgp.secretKeyCount === 0
                      ? qsTr("Import the private key your password store is encrypted for, or generate a new one")
                      : qsTr("New and edited passwords in %1 are encrypted for the selected keys. Existing passwords are not re-encrypted.")
                        .arg(dialog.dir.length > 0 ? dialog.dir : qsTr("the store"))
                wrapMode: Text.Wrap
                font.pixelSize: Theme.fontSizeSmall
                color: Theme.highlightColor
            }

            Repeater {
                model: dialog.keys

                TextSwitch {
                    text: modelData.uid || modelData.keyId || modelData.fingerprint
                    description: modelData.unknown ? qsTr("Not on this phone, import it to save passwords")
                                                   : modelData.keyId + (modelData.secret ? " · " + qsTr("private") : "")
                    // One the store has can always be turned off
                    enabled: modelData.usable || modelData.recipients.length > 0
                    checked: dialog.isSelected(modelData)
                    onClicked: dialog.select(modelData, checked)
                }
            }

            Item {
                width: 1
                height: Theme.paddingLarge
            }

            ButtonLayout {
                Button {
                    text: qsTr("Generate key")
                    visible: pgp.secretKeyCount === 0
                    onClicked: pageStack.push(Qt.resolvedUrl("GenerateKeyDialog.qml"))
                }
                Button {
                    text: qsTr("Manage keys")
                    onClicked: pageStack.push(Qt.resolvedUrl("KeysPage.qml"))
                }
            }

            TextSwitch {
                id: gitSwitch

                visible: !git.isRepo && git.available
                text: qsTr("Track changes with git")
                checked: true
            }

            AuthorFields {
                id: authorFields

                needed: dialog.authorMissing && (git.isRepo || gitSwitch.checked)
            }
        }

        VerticalScrollDecorator { }
    }

    Connections {
        target: pgp
        onKeysChanged: dialog.loadKeys()
    }
}
