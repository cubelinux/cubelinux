import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Dialogs as Dialogs
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

Kirigami.ScrollablePage {
    id: page

    property var controller
    signal startRequested()
    signal stopRequested()
    signal terminalRequested()
    signal resetRequested()

    title: qsTr("Linux environment")

    actions: [
        Kirigami.Action {
            text: qsTr("Recreate VM…")
            icon.name: "view-refresh"
            enabled: !page.controller.busy
            onTriggered: page.resetRequested()
        }
    ]

    ColumnLayout {
        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        Kirigami.Heading {
            Layout.fillWidth: true
            text: qsTr("Fedora Subsystem")
            level: 1
            wrapMode: Text.Wrap
        }

        Controls.Label {
            Layout.fillWidth: true
            text: qsTr("Your private Fedora VM is stored on this device. Its disk and system changes persist between sessions.")
            opacity: 0.8
            wrapMode: Text.Wrap
        }

        Kirigami.Card {
            Layout.fillWidth: true

            contentItem: RowLayout {
                spacing: Kirigami.Units.largeSpacing

                Rectangle {
                    Layout.preferredWidth: Kirigami.Units.iconSizes.huge
                    Layout.preferredHeight: width
                    radius: width / 2
                    color: page.controller.vmRunning
                           ? Kirigami.Theme.positiveTextColor
                           : Kirigami.Theme.alternateBackgroundColor

                    Kirigami.Icon {
                        anchors.centerIn: parent
                        width: Kirigami.Units.iconSizes.large
                        height: width
                        source: page.controller.vmRunning ? "computer" : "computer-laptop"
                        color: page.controller.vmRunning
                               ? Kirigami.Theme.backgroundColor
                               : Kirigami.Theme.neutralTextColor
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: Kirigami.Units.smallSpacing

                    Kirigami.Heading {
                        Layout.fillWidth: true
                        text: qsTr("cubelinux Subsystem")
                        level: 2
                    }

                    Controls.Label {
                        Layout.fillWidth: true
                        text: page.controller.vmRunning
                              ? (page.controller.vmAcceleration === "kvm"
                                 ? qsTr("Running · KVM acceleration · %1 graphics").arg(
                                       page.controller.vmGraphics === "virgl" ? qsTr("VirGL") : qsTr("2D virtual GPU"))
                                 : qsTr("Running · software emulation (slower) · %1 graphics").arg(
                                       page.controller.vmGraphics === "virgl" ? qsTr("VirGL") : qsTr("2D virtual GPU")))
                              : qsTr("Stopped · Fedora virtual machine")
                        opacity: 0.8
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Kirigami.Units.mediumSpacing

            Controls.Button {
                text: page.controller.vmRunning ? qsTr("Stop") : qsTr("Start")
                icon.name: page.controller.vmRunning ? "media-playback-stop" : "media-playback-start"
                enabled: !page.controller.busy
                onClicked: page.controller.vmRunning
                           ? page.stopRequested() : page.startRequested()
            }

            Controls.Button {
                text: qsTr("Open terminal")
                icon.name: "utilities-terminal"
                highlighted: true
                enabled: !page.controller.busy
                onClicked: page.terminalRequested()
            }
        }

        Kirigami.Heading {
            Layout.fillWidth: true
            text: qsTr("Apps in your guest")
            level: 2
        }

        Controls.Label {
            Layout.fillWidth: true
            text: page.controller.appsStatus
            opacity: 0.8
            wrapMode: Text.Wrap
        }

        RowLayout {
            Layout.fillWidth: true

            Controls.Button {
                text: qsTr("Refresh apps")
                icon.name: "view-refresh"
                enabled: page.controller.vmRunning && !page.controller.busy
                onClicked: page.controller.refreshApps()
            }

            Controls.Button {
                text: qsTr("Share files")
                icon.name: "document-share"
                enabled: page.controller.vmRunning && !page.controller.busy
                onClicked: shareDialog.open()
            }
        }

        Flow {
            Layout.fillWidth: true
            Layout.preferredHeight: childrenRect.height
            spacing: Kirigami.Units.smallSpacing

            Repeater {
                model: page.controller.apps

                delegate: Controls.Button {
                    required property var modelData
                    text: modelData.name
                    icon.name: "applications-other"
                    enabled: page.controller.vmRunning && !page.controller.busy
                    onClicked: page.controller.launchApp(modelData.id)
                }
            }
        }

        DropArea {
            id: shareDropArea

            Layout.fillWidth: true
            Layout.preferredHeight: Kirigami.Units.gridUnit * 3
            enabled: page.controller.vmRunning && !page.controller.busy

            onDropped: function(drop) {
                const paths = []
                for (const url of drop.urls) {
                    if (url.isLocalFile())
                        paths.push(url.toLocalFile())
                }
                if (paths.length > 0) {
                    drop.acceptProposedAction()
                    page.controller.shareFiles(paths)
                }
            }

            Rectangle {
                anchors.fill: parent
                radius: Kirigami.Units.cornerRadius
                color: shareDropArea.containsDrag
                       ? Kirigami.Theme.highlightColor
                       : Kirigami.Theme.alternateBackgroundColor
                opacity: shareDropArea.containsDrag ? 0.22 : 0.72
                border.color: Kirigami.Theme.separatorColor

                Controls.Label {
                    anchors.centerIn: parent
                    text: shareDropArea.containsDrag
                          ? qsTr("Drop files to copy them into guest Downloads")
                          : qsTr("Drop files here to copy them into guest Downloads")
                    wrapMode: Text.Wrap
                }
            }
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            visible: page.controller.busy || page.controller.progress.length > 0
            text: page.controller.progress
            type: page.controller.progressTitle.toLowerCase().includes("failed")
                  ? Kirigami.MessageType.Error : Kirigami.MessageType.Information
        }

        Controls.BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            running: page.controller.busy
            visible: page.controller.busy
        }

        Item { Layout.fillHeight: true }
    }

    Dialogs.FileDialog {
        id: shareDialog
        title: qsTr("Share files with the guest")
        fileMode: Dialogs.FileDialog.OpenFiles
        onAccepted: {
            const paths = []
            for (const url of selectedFiles)
                paths.push(url.toLocalFile())
            page.controller.shareFiles(paths)
        }
    }
}
