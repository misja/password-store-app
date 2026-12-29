import QtQuick 2.0
import Sailfish.Silica 1.0

// Who git says made a change, for dialogs. Kept in the settings by save().
Column {
    id: root

    // Whether the user has to fill them in
    property bool needed: true
    readonly property bool complete: !needed || (nameField.text.trim().length > 0 && emailField.text.trim().length > 0)

    property string suggestedName
    property string suggestedEmail

    // Fills in the user ID of a key, unless the user typed something
    function suggest(userId) {
        if (nameField.text !== suggestedName || emailField.text !== suggestedEmail)
            return
        var email = userId.match(/<([^<>]+)>\s*$/) || userId.match(/^(\S+@\S+)$/)
        suggestedEmail = email ? email[1] : ""
        suggestedName = userId === suggestedEmail ? "" : userId.replace(/\s*[(<].*$/, "")
        nameField.text = suggestedName
        emailField.text = suggestedEmail
    }

    function save() {
        if (!needed)
            return
        appSettings.gitAuthorName = nameField.text.trim()
        appSettings.gitAuthorEmail = emailField.text.trim()
    }

    function edit() {
        nameField.focus = true
    }

    width: parent.width
    visible: needed

    TextField {
        id: nameField

        width: parent.width
        label: qsTr("Author name")
        placeholderText: label
        text: appSettings.gitAuthorName
        EnterKey.iconSource: "image://theme/icon-m-enter-next"
        EnterKey.onClicked: emailField.focus = true
    }

    TextField {
        id: emailField

        width: parent.width
        label: qsTr("Author email")
        placeholderText: label
        text: appSettings.gitAuthorEmail
        inputMethodHints: Qt.ImhEmailCharactersOnly | Qt.ImhNoPredictiveText
        EnterKey.iconSource: "image://theme/icon-m-enter-close"
        EnterKey.onClicked: focus = false
    }

    Label {
        x: Theme.horizontalPageMargin
        width: parent.width - 2 * Theme.horizontalPageMargin
        text: qsTr("Git records these with every change")
        wrapMode: Text.Wrap
        font.pixelSize: Theme.fontSizeExtraSmall
        color: Theme.secondaryHighlightColor
    }
}
