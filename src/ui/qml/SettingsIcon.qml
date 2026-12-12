import QtQuick
import "Theme.js" as Theme

Item {
    id: root
    width: 18
    height: 18
    Accessible.ignored: true

    property string kind: "mic"
    property color color: Theme.muted

    onKindChanged: canvas.requestPaint()
    onColorChanged: canvas.requestPaint()

    Canvas {
        id: canvas
        anchors.fill: parent
        antialiasing: true

        onPaint: {
            var ctx = getContext("2d");
            ctx.reset();
            ctx.clearRect(0, 0, width, height);
            ctx.strokeStyle = root.color;
            ctx.fillStyle = root.color;
            ctx.lineWidth = 1.4;
            ctx.lineCap = "round";
            ctx.lineJoin = "round";

            if (root.kind === "mic") {
                ctx.beginPath();
                ctx.moveTo(7, 5);
                ctx.quadraticCurveTo(7, 3, 9, 3);
                ctx.quadraticCurveTo(11, 3, 11, 5);
                ctx.lineTo(11, 9);
                ctx.quadraticCurveTo(11, 11, 9, 11);
                ctx.quadraticCurveTo(7, 11, 7, 9);
                ctx.closePath();
                ctx.stroke();
                ctx.beginPath();
                ctx.arc(9, 9, 5, 0, Math.PI, false);
                ctx.stroke();
                ctx.beginPath();
                ctx.moveTo(9, 14);
                ctx.lineTo(9, 16);
                ctx.moveTo(6, 16);
                ctx.lineTo(12, 16);
                ctx.stroke();
            } else if (root.kind === "cancel") {
                ctx.beginPath();
                ctx.moveTo(5, 5);
                ctx.lineTo(13, 13);
                ctx.moveTo(13, 5);
                ctx.lineTo(5, 13);
                ctx.stroke();
            } else if (root.kind === "wave") {
                ctx.beginPath();
                ctx.moveTo(3, 8);
                ctx.lineTo(3, 10);
                ctx.moveTo(6, 5);
                ctx.lineTo(6, 13);
                ctx.moveTo(9, 2);
                ctx.lineTo(9, 16);
                ctx.moveTo(12, 6);
                ctx.lineTo(12, 12);
                ctx.moveTo(15, 8);
                ctx.lineTo(15, 10);
                ctx.stroke();
            } else if (root.kind === "list") {
                ctx.beginPath();
                ctx.moveTo(4, 6);
                ctx.lineTo(14, 6);
                ctx.moveTo(4, 10);
                ctx.lineTo(14, 10);
                ctx.moveTo(4, 14);
                ctx.lineTo(10, 14);
                ctx.stroke();
            } else if (root.kind === "shield") {
                ctx.beginPath();
                ctx.moveTo(9, 2);
                ctx.lineTo(15, 5);
                ctx.lineTo(14, 11);
                ctx.lineTo(9, 16);
                ctx.lineTo(4, 11);
                ctx.lineTo(3, 5);
                ctx.closePath();
                ctx.stroke();
            } else if (root.kind === "info") {
                ctx.beginPath();
                ctx.arc(9, 9, 6, 0, Math.PI * 2, false);
                ctx.stroke();
                ctx.beginPath();
                ctx.arc(9, 5.8, 0.8, 0, Math.PI * 2, false);
                ctx.fill();
                ctx.beginPath();
                ctx.moveTo(9, 8.4);
                ctx.lineTo(9, 12.5);
                ctx.stroke();
            } else if (root.kind === "check") {
                ctx.beginPath();
                ctx.moveTo(4.5, 9.5);
                ctx.lineTo(7.6, 12.6);
                ctx.lineTo(13.5, 5.8);
                ctx.stroke();
            } else if (root.kind === "model") {
                ctx.beginPath();
                ctx.moveTo(4, 4);
                ctx.lineTo(14, 4);
                ctx.lineTo(14, 14);
                ctx.lineTo(4, 14);
                ctx.closePath();
                ctx.stroke();
                ctx.beginPath();
                ctx.arc(9, 9, 3, 0, Math.PI * 2, false);
                ctx.stroke();
            }
        }
    }
}
