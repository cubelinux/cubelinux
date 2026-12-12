import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

Kirigami.Card {
    id: card

    property string environmentId
    property string environmentName
    property string environmentDetails
    property bool isDefault: false
    property string statusLabel
    property string statusIcon
    property color statusColor: Kirigami.Theme.textColor
    property bool operationBusy: false
    property bool canOpen: true
    property bool canManage: true
    property url logoSource: "cubelinux-icon.png"

    padding: Kirigami.Units.largeSpacing

    signal openRequested(string environmentId)
    signal settingsRequested(string environmentId, string environmentName)
    signal destroyRequested(string environmentId)

    contentItem: ColumnLayout {
        spacing: Kirigami.Units.largeSpacing

        RowLayout {
            Layout.fillWidth: true
            spacing: Kirigami.Units.mediumSpacing

            Image {
                source: card.logoSource
                sourceSize.width: 128
                sourceSize.height: 128
                fillMode: Image.PreserveAspectFit
                smooth: true
                Layout.preferredWidth: 64
                Layout.preferredHeight: 64
                Accessible.ignored: true
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    spacing: Kirigami.Units.mediumSpacing

                    Kirigami.Heading {
                        text: card.environmentName
                        level: 2
                    }

                    Controls.Label {
                        visible: card.isDefault
                        text: qsTr("Default")
                        font.weight: Font.DemiBold
                        color: Kirigami.Theme.neutralTextColor
                    }
                }

                Controls.Label {
                    text: card.environmentDetails
                    color: Kirigami.Theme.neutralTextColor
                }
            }

            RowLayout {
                spacing: Kirigami.Units.smallSpacing

                Kirigami.Icon {
                    id: statusIconItem
                    source: card.statusIcon
                    color: card.statusColor
                    implicitWidth: Kirigami.Units.iconSizes.medium
                    implicitHeight: Kirigami.Units.iconSizes.medium
                    Accessible.ignored: true

                    RotationAnimation on rotation {
                        from: 0
                        to: 360
                        duration: 1000
                        loops: Animation.Infinite
                        running: card.operationBusy
                        onRunningChanged: if (!running) statusIconItem.rotation = 0
                    }
                }

                Controls.Label {
                    text: card.statusLabel
                    color: card.statusColor
                    font.bold: true
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Kirigami.Units.mediumSpacing

            Controls.Label {
                Layout.fillWidth: true
                text: qsTr("Your apps and tools are ready to use.")
                color: Kirigami.Theme.neutralTextColor
                wrapMode: Text.Wrap
                verticalAlignment: Text.AlignVCenter
            }

            Controls.Button {
                Layout.alignment: Qt.AlignVCenter
                text: qsTr("Open terminal")
                icon.name: "utilities-terminal"
                highlighted: true
                enabled: card.canOpen
                onClicked: card.openRequested(card.environmentId)
            }

            Controls.ToolButton {
                Layout.alignment: Qt.AlignVCenter
                icon.name: "overflow-menu"
                Accessible.name: qsTr("Environment actions")
                Controls.ToolTip.text: qsTr("Environment actions")
                enabled: card.canManage
                onClicked: environmentMenu.open()

                Controls.Menu {
                    id: environmentMenu

                    Controls.MenuItem {
                        text: qsTr("Environment settings")
                        icon.name: "configure"
                        onTriggered: card.settingsRequested(card.environmentId, card.environmentName)
                    }

                    Controls.MenuItem {
                        text: qsTr("Destroy cubelinux Runtime…")
                        icon.name: "edit-delete"
                        onTriggered: card.destroyRequested(card.environmentId)
                    }
                }
            }
        }
    }
}
