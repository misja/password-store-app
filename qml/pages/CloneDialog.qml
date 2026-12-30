import QtQuick 2.0
import Sailfish.Silica 1.0
import "../components"

Dialog {
    id: dialog

    readonly property bool missingKey: appSettings.gitAuth === "ssh-key" && !git.hasSshKey

    allowedOrientations: Orientation.All
    canAccept: urlField.text.trim().length > 0 && git.available && !missingKey && authorFields.complete

    // Not bindings, these change while the dialog closes
    Component.onCompleted: {
        errorLabel.text = app.cloneError
        authorFields.needed = !git.authorKnown
        urlField.focus = app.cloneError.length === 0
    }

    acceptDestination: git.needsPassword ? Qt.resolvedUrl("GitPasswordDialog.qml") : null
    acceptDestinationAction: PageStackAction.Replace

    onAccepted: {
        authorFields.save()
        app.clone(urlField.text.trim(), acceptDestinationInstance)
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width

            DialogHeader {
                title: qsTr("Clone store")
                acceptText: qsTr("Clone")
            }

            Label {
                id: errorLabel

                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                visible: text.length > 0
                wrapMode: Text.Wrap
                font.pixelSize: Theme.fontSizeSmall
                color: Theme.errorColor
            }

            TextField {
                id: urlField

                width: parent.width
                text: app.cloneUrl
                label: qsTr("Address")
                placeholderText: "git@example.com:me/password-store.git"
                inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                EnterKey.iconSource: "image://theme/icon-m-enter-close"
                EnterKey.onClicked: focus = false
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                visible: !git.available
                text: qsTr("git is not installed. Install it with: devel-su pkcon install git openssh-clients")
                wrapMode: Text.Wrap
                color: Theme.errorColor
            }

            GitAuthSettings { }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                visible: dialog.missingKey
                text: qsTr("Pick or generate an SSH key to clone")
                wrapMode: Text.Wrap
                color: Theme.errorColor
            }

            AuthorFields {
                id: authorFields
            }
        }

        VerticalScrollDecorator { }
    }
}
