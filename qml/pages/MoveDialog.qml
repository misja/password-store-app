import QtQuick 2.0
import Sailfish.Silica 1.0

Dialog {
    id: dialog

    property string path
    // The version of the entry the user saw, if any
    property string blob
    property Item entryPage
    readonly property bool isFolder: store.isFolder(path)
    readonly property string newPath: store.join(folderBox.folder, nameField.text.trim())
    readonly property string pathError: {
        var error = store.validatePath(nameField.text.trim())
        if (error.length === 0 && newPath !== path && (store.exists(newPath) || store.isFolder(newPath)))
            error = qsTr("%1 already exists").arg(newPath)
        return error
    }

    allowedOrientations: Orientation.All
    canAccept: pathError.length === 0 && newPath !== path

    onAccepted: app.move(path, newPath, blob, entryPage)

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width

            DialogHeader {
                title: dialog.isFolder ? qsTr("Move folder") : qsTr("Move password")
                acceptText: qsTr("Move")
            }

            TextField {
                id: nameField

                width: parent.width
                label: qsTr("Name")
                placeholderText: label
                errorHighlight: dialog.pathError.length > 0
                description: dialog.pathError
                text: store.nameOf(dialog.path)
                inputMethodHints: Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                EnterKey.iconSource: "image://theme/icon-m-enter-close"
                EnterKey.onClicked: focus = false
            }

            ValueButton {
                id: folderBox

                property string folder: store.folderOf(dialog.path)

                label: qsTr("Folder")
                value: folder.length > 0 ? folder : qsTr("Store root")
                onClicked: {
                    var picker = pageStack.push(Qt.resolvedUrl("FolderPickerPage.qml"), { exclude: dialog.isFolder ? dialog.path : "" })
                    picker.selected.connect(function(folder) { folderBox.folder = folder })
                }
            }
        }

        VerticalScrollDecorator { }
    }
}
