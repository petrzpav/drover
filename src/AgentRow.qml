import QtQuick
import QtQuick.Layouts

// One agent in the sidebar, drawn like an Omarchy menu entry: the selected
// one gets a faint fill, a faint border, and accent text.
Rectangle {
    id: row
    required property int index
    required property string paneId
    required property string title
    required property string kind
    required property string status
    required property string workspace
    required property string cwd
    // The saved herdr machine it runs on (a phone, say); empty here.
    required property string machine
    property bool selected: false
    // Picked up and carried over the others: solid, so they don't show
    // through it.
    property bool lifted: false
    property string statusText: ""
    signal picked()
    signal opened()

    // The workspace is shown only when it says more than the folder does.
    readonly property bool workspaceIsFolder: cwd === "~/" + workspace || cwd.endsWith("/" + workspace)
                                              || cwd === "~" || workspace === ""
    readonly property string place: (machine !== "" ? machine + " · " : "") + (workspaceIsFolder ? cwd : workspace + " · " + cwd)
    readonly property bool showKind: kind !== "" && !title.toLowerCase().includes(kind.toLowerCase())

    height: rowContent.implicitHeight + 18
    radius: theme.radius
    color: lifted ? Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.12))
         : selected || hover.hovered ? Qt.alpha(theme.foreground, 0.08) : Qt.alpha(theme.foreground, 0)
    Behavior on color { ColorAnimation { duration: 120; easing.type: Easing.OutCubic } }
    border.width: selected || lifted ? 1 : 0
    border.color: Qt.alpha(theme.border, 0.25)

    HoverHandler { id: hover; cursorShape: Qt.PointingHandCursor }
    TapHandler {
        onTapped: row.picked()
        onDoubleTapped: row.opened()
    }

    RowLayout {
        id: rowContent
        anchors.fill: parent
        anchors.leftMargin: 12
        anchors.rightMargin: 10
        spacing: 10

        StatusDot { status: row.status; size: 8 }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 3
            Text {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: row.title
                color: theme.foreground
                elide: Text.ElideRight
            }
            Text {
                Layout.fillWidth: true
                textFormat: Text.PlainText
                text: row.statusText + (row.showKind ? " · " + row.kind : "") + " · " + row.place
                color: Qt.alpha(theme.foreground, 0.55)
                elide: Text.ElideMiddle
            }
        }
    }
}
