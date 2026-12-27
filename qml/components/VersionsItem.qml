import QtQuick 2.0
import Sailfish.Silica 1.0

// Says that an entry has several versions, tapping it opens the choice
BackgroundItem {
    id: root

    property alias text: label.text
    property alias description: descriptionLabel.text

    width: parent ? parent.width : implicitWidth
    height: Math.max(Theme.itemSizeMedium, column.height + 2 * Theme.paddingMedium)

    Icon {
        id: icon

        x: Theme.horizontalPageMargin
        anchors.verticalCenter: parent.verticalCenter
        source: "image://theme/icon-m-warning"
        highlighted: root.highlighted
    }

    Column {
        id: column

        anchors {
            left: icon.right
            leftMargin: Theme.paddingMedium
            right: parent.right
            rightMargin: Theme.horizontalPageMargin
            verticalCenter: parent.verticalCenter
        }

        Label {
            id: label

            width: parent.width
            truncationMode: TruncationMode.Fade
            color: root.highlighted ? Theme.highlightColor : Theme.primaryColor
        }
        Label {
            id: descriptionLabel

            width: parent.width
            visible: text.length > 0
            font.pixelSize: Theme.fontSizeExtraSmall
            wrapMode: Text.Wrap
            color: root.highlighted ? Theme.secondaryHighlightColor : Theme.secondaryColor
        }
    }
}
