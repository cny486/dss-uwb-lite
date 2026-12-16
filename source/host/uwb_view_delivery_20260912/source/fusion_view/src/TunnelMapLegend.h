#pragma once
#include <QPainter>

// Symbols and colors of the Lite tunnel map.
inline QSize tunnelLegendSize(const QFontMetrics& fm) {
    return {fm.horizontalAdvance(QStringLiteral("待确认基站"))+44,6*(fm.height()+2)+8};
}
inline void drawTunnelLegend(QPainter& painter, const QRect& box) {
    painter.save();
    painter.setClipping(false);
    painter.setPen(Qt::black);
    painter.setBrush(Qt::white);
    painter.drawRect(box.adjusted(0,0,-1,-1));
    const QColor colors[]{"#dc322f","#b86d12","#2563ba","#7a8493","#167d75","#28a745"};
    const QString names[]{QStringLiteral("初始基站"),QStringLiteral("待确认基站"),QStringLiteral("机器狗"),QStringLiteral("位置过期"),QStringLiteral("人工推进站"),QStringLiteral("联合优化")};
    const int height = painter.fontMetrics().height()+2;
    for (int i=0; i<6; ++i) {
        const QPointF p(box.left()+16,box.top()+4+(i+0.5)*height);
        painter.setPen(colors[i]);
        painter.setBrush(colors[i]);
        if (i==0 || i==4 || i==5) painter.drawRect(QRectF(p-QPointF(4,4),QSizeF(8,8)));
        if (i==1) painter.drawPolygon(QPolygonF{p+QPointF(0,-5),p+QPointF(5,0),p+QPointF(0,5),p+QPointF(-5,0)});
        if (i==2) painter.drawEllipse(p,4,4);
        if (i==3) {
            painter.drawLine(p-QPointF(5,5),p+QPointF(5,5));
            painter.drawLine(p+QPointF(-5,5),p+QPointF(5,-5));
        }
        painter.setPen(Qt::black);
        painter.drawText(QRectF(box.left()+30,p.y()-height/2.,box.width()-31,height), Qt::AlignLeft|Qt::AlignVCenter,names[i]);
    }
    painter.restore();
}
