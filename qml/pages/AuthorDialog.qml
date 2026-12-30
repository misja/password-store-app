import QtQuick 2.0
import Sailfish.Silica 1.0
import "../components"

Dialog {
    allowedOrientations: Orientation.All
    canAccept: authorFields.complete

    Component.onCompleted: authorFields.edit()

    onAccepted: {
        authorFields.save()
        // What could not be committed without an author
        if (git.isRepo)
            git.commitChanges(app.storeResult(""))
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width

            DialogHeader {
                title: qsTr("Git author")
                acceptText: qsTr("Save")
            }

            AuthorFields {
                id: authorFields
            }
        }

        VerticalScrollDecorator { }
    }
}
