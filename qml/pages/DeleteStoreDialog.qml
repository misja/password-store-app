import QtQuick 2.0
import Sailfish.Silica 1.0

Dialog {
    id: dialog

    // What the git server has of the store: "none", "partial" or "full", and
    // empty until that is known
    property string copy

    allowedOrientations: Orientation.All
    canAccept: copy.length > 0
    acceptDestination: app.rootPage
    acceptDestinationAction: PageStackAction.Pop

    Component.onCompleted: git.checkServerCopy(function(result) { dialog.copy = result.copy })

    onAccepted: app.deleteStore()

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width
            spacing: Theme.paddingMedium

            DialogHeader {
                title: qsTr("Delete store")
                acceptText: qsTr("Delete")
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                text: qsTr("Deletes all passwords and their history from this phone. Your keys stay.")
                wrapMode: Text.Wrap
                color: Theme.highlightColor
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                text: dialog.copy === "none" ? qsTr("There is no copy on a git server. The passwords will be lost.")
                    : dialog.copy === "partial" ? qsTr("The git server may not have all passwords of this store. What it doesn't have will be lost.")
                    : dialog.copy === "full" ? qsTr("The git server is not changed.") : ""
                wrapMode: Text.Wrap
                color: dialog.copy === "full" ? Theme.highlightColor : Theme.errorColor
            }
        }

        VerticalScrollDecorator { }
    }
}
