import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

Kirigami.ApplicationWindow {
    id: root

    title: qsTr("Linux Subsystem")
    width: 860
    height: 680
    minimumWidth: 680
    minimumHeight: 540
    visible: true

    Component {
        id: aboutPage

        AboutApplicationPage {
            applicationName: qsTr("Linux Subsystem")
            productName: qsTr("Linux Subsystem")
            description: qsTr("A local Fedora virtual machine, ready to use offline.")
            version: softwareVersion
            homepage: "https://cubelinux.github.io"
            bugAddress: "https://github.com/cubelinux/cubelinux/issues"
            copyrightStatement: "Copyright © 2026 VIREAK KEOSOKVIBOL <vireakvibol@gmail.com>"
            components: JSON.parse(aboutComponentsJson)
        }
    }

    pageStack.globalToolBar.showNavigationButtons: Kirigami.ApplicationHeaderStyle.ShowBackButton

    pageStack.initialPage: Kirigami.Page {
        id: homePage
        title: setupController.ready ? qsTr("Linux Subsystem") : qsTr("Set up Linux")
        padding: Kirigami.Units.largeSpacing

        actions: [
            Kirigami.Action {
                text: qsTr("About Linux Subsystem")
                icon.name: "help-about"
                onTriggered: root.pageStack.layers.push(aboutPage)
            }
        ]

        StackLayout {
            anchors.fill: parent
            currentIndex: setupController.ready ? 1 : 0

            SetupWelcomePage {
                Layout.fillWidth: true
                Layout.fillHeight: true
                busy: setupController.busy
                progress: setupController.progress
                failed: setupController.setupFailed
                onSetupRequested: setupController.setup()
            }

            WorkspacePage {
                Layout.fillWidth: true
                Layout.fillHeight: true
                controller: setupController
                onStartRequested: setupController.startVm()
                onStopRequested: setupController.stopVm()
                onTerminalRequested: setupController.openTerminal()
                onResetRequested: resetDialog.open()
            }
        }

        Kirigami.Dialog {
            id: resetDialog

            modal: true
            title: qsTr("Recreate the Fedora VM?")
            width: Math.min(root.width - Kirigami.Units.largeSpacing * 2, 520)
            anchors.centerIn: parent
            padding: Kirigami.Units.largeSpacing
            showCloseButton: true
            standardButtons: Kirigami.Dialog.NoButton

            ColumnLayout {
                spacing: Kirigami.Units.mediumSpacing

                Controls.Label {
                    Layout.fillWidth: true
                    text: qsTr("This removes the guest's installed apps, settings, and files, then creates a new VM from the guest image bundled with this cubelinux version. Files on the host are not deleted. This cannot be undone.")
                    wrapMode: Text.Wrap
                }

                Controls.CheckBox {
                    id: resetAcknowledged
                    Layout.fillWidth: true
                    text: qsTr("I understand this permanently deletes the guest's data.")
                }
            }

            customFooterActions: [
                Kirigami.Action {
                    text: qsTr("Cancel")
                    icon.name: "dialog-cancel"
                    onTriggered: resetDialog.close()
                },
                Kirigami.Action {
                    text: qsTr("Recreate VM")
                    icon.name: "view-refresh"
                    enabled: resetAcknowledged.checked && !setupController.busy
                    onTriggered: {
                        resetAcknowledged.checked = false
                        setupController.resetVm()
                        resetDialog.close()
                    }
                }
            ]

            onClosed: resetAcknowledged.checked = false
        }

        Timer {
            interval: 1500
            repeat: true
            running: true
            onTriggered: setupController.refreshStatus()
        }
    }
}
