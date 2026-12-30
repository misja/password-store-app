import QtQuick 2.0
import Sailfish.Silica 1.0
import "../components"

Page {
    id: page

    allowedOrientations: Orientation.All

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        PullDownMenu {
            busy: git.busy || git.syncing
            visible: git.available

            MenuItem {
                text: qsTr("Create git repository")
                visible: !git.isRepo
                enabled: !app.cloning && !app.deleting
                onClicked: app.withAuthor(function() { git.init(app.gitResult(qsTr("Git repository created"))) })
            }
            MenuItem {
                text: qsTr("History")
                visible: git.isRepo
                onClicked: pageStack.push(Qt.resolvedUrl("GitLogPage.qml"))
            }
            MenuItem {
                text: qsTr("Push")
                visible: git.remoteUrl.length > 0
                enabled: !git.syncing
                onClicked: app.push()
            }
            MenuItem {
                text: qsTr("Pull")
                visible: git.remoteUrl.length > 0
                enabled: !git.syncing
                onClicked: app.pull()
            }
            MenuItem {
                text: qsTr("Sync")
                visible: git.remoteUrl.length > 0
                enabled: !git.syncing
                onClicked: app.sync()
            }
        }

        Column {
            id: column

            width: parent.width

            PageHeader {
                title: qsTr("Git server")
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                visible: text.length > 0
                text: app.syncError
                wrapMode: Text.Wrap
                font.pixelSize: Theme.fontSizeSmall
                color: Theme.errorColor
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                visible: !git.available
                text: qsTr("git is not installed. Install it with: devel-su pkcon install git openssh-clients")
                wrapMode: Text.Wrap
                color: Theme.errorColor
            }

            ValueButton {
                visible: git.isRepo
                enabled: !git.syncing
                label: qsTr("Address")
                value: git.remoteUrlDisplay || qsTr("None")
                onClicked: {
                    var dialog = pageStack.push(Qt.resolvedUrl("GitServerDialog.qml"))
                    dialog.accepted.connect(function() { app.setServer(dialog.url, page) })
                }
            }

            GitAuthSettings { }

            Item {
                width: 1
                height: Theme.paddingLarge
                visible: forgetButton.visible
            }

            Button {
                id: forgetButton

                anchors.horizontalCenter: parent.horizontalCenter
                visible: appSettings.gitAuth === "password"
                enabled: !git.needsPassword
                text: qsTr("Forget password")
                onClicked: git.forgetPassword()
            }

            SectionHeader {
                text: qsTr("Commits")
            }

            ValueButton {
                label: qsTr("Author")
                value: appSettings.gitAuthorName.length > 0 && appSettings.gitAuthorEmail.length > 0
                       ? appSettings.gitAuthorName + " <" + appSettings.gitAuthorEmail + ">"
                       : git.authorKnown ? qsTr("Set in git") : qsTr("None")
                onClicked: pageStack.push(Qt.resolvedUrl("AuthorDialog.qml"))
            }

            TextSwitch {
                text: qsTr("Rebase when pulling")
                description: qsTr("Otherwise pulling merges")
                checked: appSettings.rebaseOnPull
                onCheckedChanged: appSettings.rebaseOnPull = checked
            }
        }

        VerticalScrollDecorator { }
    }
}
