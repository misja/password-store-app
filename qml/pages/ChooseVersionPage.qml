import QtQuick 2.0
import Sailfish.Silica 1.0
import "../components"

// Shows where the versions of an entry differ, to choose the one to keep
Page {
    id: page

    property string path
    // The entry's page if it is below this one
    property Item entryPage
    property bool chosen
    property bool loading: true
    // From the store, to choose only between what is shown here
    property var versions: []
    // For each version: path, error, rows [{label, value, secret, copyable}]
    property var shown: []
    property var times: ({})
    // Labels of what all versions have in common
    property var common: []
    property bool same

    // Loads again if the versions changed since, by a sync for instance
    function load() {
        var wanted = store.versions(path)
        remorse.cancel()
        versions = wanted
        if (wanted.length < 2) {
            if (app.isAlive(entryPage))
                entryPage.reload(wanted[0].path)
            close()
            return
        }
        loading = true
        // A passphrase dialog for the versions before
        if (app.isAlive(page) && pageStack.currentPage !== page) {
            pageStack.completeAnimation()
            pageStack.pop(page)
        }
        decryptNext(wanted, [])
    }

    function isCurrent(wanted) {
        return JSON.stringify(wanted) === JSON.stringify(versions)
    }

    // One after the other, so the passphrase is asked for once
    function decryptNext(wanted, results) {
        if (!isCurrent(wanted))
            return
        if (results.length === wanted.length) {
            show(results)
            return
        }
        app.decrypt(wanted[results.length].path, function(result) {
            if (!isCurrent(wanted))
                return
            if (result.cancelled)
                close()
            else
                decryptNext(wanted, results.concat([result]))
        }, page)
    }

    // All parts of an entry, by a key that is the same in every version
    function parts(text) {
        var entry = entryParser.parse(text)
        var result = {}
        function add(label, value, secret, copyable) {
            var key = label
            for (var n = 2; result[key] !== undefined; ++n)
                key = label + "\n" + n
            result[key] = { label: label, value: value, secret: secret, copyable: copyable }
        }
        if (entry.hasPassword)
            add(qsTr("Password"), entry.password, true, true)
        // As written, the parser only takes the first one that is valid
        var codes = text.split("\n").filter(function(line) { return /^\s*(otpauth:\/\/totp|totp:)/i.test(line) })
        if (codes.length > 0)
            add(qsTr("One-time code"), codes.join("\n"), false, false)
        if (entry.username.length > 0)
            add(qsTr("Username"), entry.username, false, true)
        for (var i = 0; i < entry.fields.length; ++i)
            add(entry.fields[i].key, entry.fields[i].value, false, true)
        if (entry.extraContent.length > 0)
            add(qsTr("Notes"), entry.extraContent, false, true)
        return result
    }

    function show(results) {
        var readable = results.filter(function(result) { return result.ok })
        var all = readable.map(function(result) { return parts(result.text) })
        var equal = {}
        var labels = []
        if (all.length > 1 && all.length === results.length) {
            Object.keys(all[0]).forEach(function(key) {
                equal[key] = all.every(function(other) {
                    return other[key] !== undefined && other[key].value === all[0][key].value
                })
                if (equal[key])
                    labels.push(all[0][key].label)
            })
        }
        same = readable.length === results.length
                && results.every(function(result) { return result.text === results[0].text })
        // The texts differ in something that isn't a part of an entry
        var whole = !same && all.length > 1 && all.every(function(other) {
            return Object.keys(other).every(function(key) { return equal[key] })
        })
        common = whole ? [] : labels
        var next = 0
        shown = results.map(function(result, index) {
            var rows = []
            if (result.ok) {
                var own = all[next++]
                if (whole)
                    rows = [{ label: qsTr("Contents"), value: result.text, secret: true, copyable: true }]
                else
                    rows = Object.keys(own).filter(function(key) { return !equal[key] }).map(function(key) {
                        // Of a one-time code only say how it compares
                        if (!own[key].copyable) {
                            var unique = all.every(function(other) {
                                return other === own || other[key] === undefined
                            })
                            own[key].value = all.length < results.length ? qsTr("Not compared")
                                                                         : unique ? qsTr("Only in this version") : qsTr("Different")
                        }
                        return own[key]
                    })
            }
            return { path: versions[index].path, error: result.ok ? "" : result.error, rows: rows }
        })
        loading = false
        for (var i = 0; i < versions.length; ++i)
            loadTime(versions[i].blob)
    }

    function loadTime(blob) {
        if (!git.isRepo || times[blob] !== undefined)
            return
        git.firstCommitted(blob, function(result) {
            if (!app.isAlive(page) || !result.time)
                return
            var changed = {}
            for (var known in times)
                changed[known] = times[known]
            changed[blob] = result.time
            times = changed
        })
    }

    function choose(version) {
        var from = versions
        remorse.execute(qsTr("Using this version"), function() {
            chosen = true
            app.chooseVersion(version, from, entryPage)
            page.close()
        })
    }

    function close() {
        if (!app.isAlive(page))
            return
        pageStack.completeAnimation()
        pageStack.pop(pageStack.previousPage(page))
    }

    allowedOrientations: Orientation.All
    Component.onCompleted: load()
    // Too early to close while the page is being opened
    onStatusChanged: {
        if (status === PageStatus.Active && versions.length < 2)
            close()
    }

    Connections {
        target: store
        onChanged: {
            if (!page.chosen && JSON.stringify(store.versions(page.path)) !== JSON.stringify(page.versions))
                page.load()
        }
    }

    // Like an entry, don't leave this open
    Timer {
        interval: appSettings.showTime * 1000
        running: appSettings.showTime > 0 && !page.loading && page.status === PageStatus.Active && !remorse.active
        onTriggered: page.close()
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width
            visible: !page.loading

            PageHeader {
                title: qsTr("Choose version")
                description: page.versions.length > 0 ? page.versions[0].path : page.path
            }

            Repeater {
                model: page.same ? [] : page.shown

                Column {
                    id: version

                    property var time: page.times[page.versions[index] ? page.versions[index].blob : ""]
                    property bool readable: modelData.error.length === 0

                    width: column.width

                    SectionHeader {
                        text: index === 0 ? qsTr("Current version") : qsTr("Other version")
                    }
                    Label {
                        x: Theme.horizontalPageMargin
                        width: parent.width - 2 * Theme.horizontalPageMargin
                        visible: !!version.time
                        text: version.time ? qsTr("Changed %1, %2").arg(Format.formatDate(version.time, Formatter.DateMedium))
                                                                   .arg(Format.formatDate(version.time, Formatter.TimeValue))
                                           : ""
                        horizontalAlignment: Text.AlignRight
                        font.pixelSize: Theme.fontSizeExtraSmall
                        color: Theme.secondaryHighlightColor
                    }
                    Label {
                        x: Theme.horizontalPageMargin
                        width: parent.width - 2 * Theme.horizontalPageMargin
                        visible: !version.readable
                        text: qsTr("Could not decrypt: %1").arg(modelData.error)
                        wrapMode: Text.Wrap
                        color: Theme.highlightColor
                    }
                    Repeater {
                        model: modelData.rows

                        FieldItem {
                            enabled: modelData.copyable
                            label: modelData.label
                            value: modelData.value
                            secret: modelData.secret
                            revealed: !modelData.secret || appSettings.showPassword
                        }
                    }
                    Item {
                        width: parent.width
                        height: Theme.paddingMedium
                    }
                    Button {
                        anchors.horizontalCenter: parent.horizontalCenter
                        visible: version.readable
                        enabled: !git.busy && !remorse.active
                        text: qsTr("Use this version")
                        onClicked: page.choose(modelData.path)
                    }
                }
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                topPadding: Theme.paddingLarge
                visible: !page.same && page.common.length > 0
                text: qsTr("The same in all versions: %1").arg(page.common.join(", "))
                wrapMode: Text.Wrap
                font.pixelSize: Theme.fontSizeSmall
                color: Theme.secondaryHighlightColor
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                bottomPadding: Theme.paddingLarge
                visible: page.same
                text: qsTr("All versions are the same")
                wrapMode: Text.Wrap
                color: Theme.highlightColor
            }
            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                visible: page.same
                enabled: !git.busy && !remorse.active
                text: qsTr("Keep one")
                onClicked: page.choose(page.versions[0].path)
            }
        }

        VerticalScrollDecorator { }
    }

    RemorsePopup {
        id: remorse
    }

    BusyLabel {
        running: page.loading
        text: qsTr("Decrypting")
    }
}
