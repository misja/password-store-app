import QtQuick 2.0
import Sailfish.Silica 1.0
import "../components"

// Writes the .gpg-id of a folder, like pass init
Dialog {
    id: dialog

    property string dir
    property var keys: []
    property var selected: ({})
    property int selectedCount
    // Not a binding to git, which would take the fields away while closing
    property bool authorMissing
    readonly property var current: store.recipients(dir)

    function toggle(fingerprint, on) {
        // A new object, so bindings on selected update
        var copy = {}
        for (var key in selected)
            copy[key] = true
        if (on)
            copy[fingerprint] = true
        else
            delete copy[fingerprint]
        selected = copy
        selectedCount = Object.keys(copy).length
    }

    // Whether the store is encrypted for key already
    function isCurrent(key) {
        return current.some(function(recipient) {
            var id = recipient.toUpperCase().replace(/^0X/, "")
            return key.fingerprint === id || key.keyId === id
        })
    }

    function loadKeys() {
        pgp.listKeys(function(result) {
            if (result.ok)
                showKeys(result.keys)
            else
                app.notify(result.error)
        })
    }

    // Keeps what is selected. Of the keys that are new here, it selects the
    // ones the store has, or for a new store the only private key.
    function showKeys(newKeys) {
        function isOwn(key) {
            return !!key && key.secret && key.usable
        }
        function known(key) {
            return keys.filter(function(other) { return other.fingerprint === key.fingerprint })[0]
        }

        var chosen = newKeys.filter(function(key) {
            return selected[key.fingerprint] || (isCurrent(key) && !known(key))
        })
        var own = newKeys.filter(isOwn)
        if (current.length === 0 && chosen.length === 0 && own.length === 1 && !isOwn(known(own[0])))
            chosen = own

        var copy = {}
        chosen.forEach(function(key) { copy[key.fingerprint] = true })
        keys = newKeys
        selected = copy
        selectedCount = chosen.length
    }

    canAccept: selectedCount > 0 && authorFields.complete

    onSelectedChanged: {
        var own = keys.filter(function(key) { return key.secret && selected[key.fingerprint] })
        if (own.length === 1)
            authorFields.suggest(own[0].uid)
    }

    Component.onCompleted: {
        authorMissing = !git.authorKnown
        loadKeys()
    }

    onAccepted: {
        authorFields.save()
        var ids = Object.keys(selected)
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
                    text: modelData.uid || modelData.keyId
                    description: modelData.keyId + (modelData.secret ? " · " + qsTr("private") : "")
                    enabled: modelData.usable
                    checked: !!dialog.selected[modelData.fingerprint]
                    onClicked: dialog.toggle(modelData.fingerprint, checked)
                }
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
