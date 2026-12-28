import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

Item {
    id: page

    property url logoSource: "cubelinux-icon.png"
    property bool busy: false
    property bool failed: false
    property string progress: ""
    signal setupRequested()

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Kirigami.Units.largeSpacing
        spacing: Kirigami.Units.largeSpacing

        Item { Layout.fillHeight: true }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 38
            Layout.alignment: Qt.AlignHCenter
            spacing: Kirigami.Units.largeSpacing

            Image {
                Layout.alignment: Qt.AlignHCenter
                Layout.preferredWidth: 88
                Layout.preferredHeight: 88
                source: page.logoSource
                sourceSize.width: 128
                sourceSize.height: 128
                fillMode: Image.PreserveAspectFit
                Accessible.name: qsTr("cubelinux")
            }

            Kirigami.Heading {
                Layout.fillWidth: true
                text: qsTr("A Linux environment, ready on your device")
                level: 1
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
            }

            Controls.Label {
                Layout.fillWidth: true
                text: qsTr("cubelinux includes a Fedora virtual machine. Set it up once, then use its terminal and development tools from your desktop.")
                opacity: 0.82
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
            }

            Kirigami.InlineMessage {
                Layout.fillWidth: true
                visible: true
                text: qsTr("The guest image is included with cubelinux. Setup uses the local image and does not download a VM template.")
                type: Kirigami.MessageType.Information
            }

            Controls.Button {
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: Kirigami.Units.smallSpacing
                text: page.failed ? qsTr("Try setup again") : qsTr("Set up Linux")
                icon.name: page.failed ? "view-refresh" : "media-playback-start"
                enabled: !page.busy
                onClicked: page.setupRequested()
            }

            Controls.BusyIndicator {
                Layout.alignment: Qt.AlignHCenter
                running: page.busy
                visible: page.busy
            }

            Controls.Label {
                Layout.fillWidth: true
                visible: page.busy || page.failed
                text: page.progress
                color: page.failed ? Kirigami.Theme.negativeTextColor : Kirigami.Theme.neutralTextColor
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
            }
        }

        Item { Layout.fillHeight: true }
    }
}
