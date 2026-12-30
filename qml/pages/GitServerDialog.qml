import QtQuick 2.0
import Sailfish.Silica 1.0

Dialog {
    id: dialog

    readonly property string url: urlField.text.trim()

    allowedOrientations: Orientation.All
    canAccept: url.length > 0

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width

            DialogHeader {
                title: qsTr("Git server")
                acceptText: qsTr("Save")
            }

            TextField {
                id: urlField

                width: parent.width
                focus: true
                label: qsTr("Address")
                description: qsTr("A new server has to be empty or have the same store")
                placeholderText: "git@example.com:me/password-store.git"
                inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                EnterKey.enabled: dialog.canAccept
                EnterKey.iconSource: "image://theme/icon-m-enter-accept"
                EnterKey.onClicked: dialog.accept()

                // Not a binding, the address changes while this closes
                Component.onCompleted: text = git.remoteUrl
            }
        }

        VerticalScrollDecorator { }
    }
}
