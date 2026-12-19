// Curve knots are indexed by the distance received from the radio.
namespace {
struct CurveKnot {
  double reference, raw, offset;
  QString source;
};

class CalibrationPlot final : public QWidget {
  QVector<CurveKnot> points_;
public:
  CalibrationPlot(const QVector<CurveKnot>& points, QWidget* parent)
      : QWidget(parent), points_(points) { setMinimumSize(480,220); }

  void paintEvent(QPaintEvent*) override {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF area(88,28,width()-130,height()-78);
    const auto ink=palette().color(QPalette::Text);
    const auto accent=palette().color(QPalette::Highlight);
    double xmin=points_.first().raw, xmax=points_.last().raw;
    double ymin=0, ymax=0;
    for (const auto& k: points_) {
      ymin=std::min(ymin,k.offset);
      ymax=std::max(ymax,k.offset);
    }
    const double dx=std::max(0.05,(xmax-xmin)*0.06);
    const double dy=std::max(0.001,(ymax-ymin)*0.1);
    xmin=std::max(0.0,xmin-dx); xmax+=dx; ymin-=dy; ymax+=dy;
    p.setPen(ink);
    p.drawText(8,18,tr("补偿值 (m)"));
    p.drawText(QRectF(area.left(),height()-23,area.width(),22),Qt::AlignCenter,tr("原始实测距离 (m)"));
    for(int i=0;i<=4;++i) {
      const double t=i/4.0;
      const double y=area.bottom()-t*area.height(), x=area.left()+t*area.width();
      p.setPen(palette().color(QPalette::Mid));
      p.drawLine(QPointF(area.left(),y),QPointF(area.right(),y));
      p.setPen(ink);
      p.drawText(QRectF(0,y-10,area.left()-9,20),Qt::AlignRight|Qt::AlignVCenter,QString::number(ymin+t*(ymax-ymin),'f',3));
      p.drawText(QRectF(x-40,area.bottom()+4,80,20),Qt::AlignCenter,QString::number(xmin+t*(xmax-xmin),'f',3));
    }
    QPolygonF line;
    for (const auto& k: points_) line << QPointF(area.left()+area.width()*(k.raw-xmin)/(xmax-xmin),
                                               area.bottom()-area.height()*(k.offset-ymin)/(ymax-ymin));
    p.setPen(QPen(accent,2));
    p.drawPolyline(line);
    p.setPen(QPen(accent,1,Qt::DashLine));
    p.drawLine(QPointF(area.left(),line.first().y()),line.first());
    p.drawLine(line.last(),QPointF(area.right(),line.last().y()));
    p.setBrush(accent);
    for (const auto& pt: line) p.drawEllipse(pt,4,4);
  }
};

void showCalibrationCurve(QWidget* owner,int channel,QVector<CurveKnot> points,bool draft) {
  auto tr=[](const char* s){return AppWindow::tr(s);};
  if (points.isEmpty()) {
    QMessageBox::information(owner,tr("补偿曲线"),tr("当前通道还没有标定点。请先进行自动标定或手动补充。"));
    return;
  }
  std::sort(points.begin(),points.end(),[](auto& a,auto& b){return a.raw<b.raw;});
  QDialog dialog(owner);
  dialog.setWindowTitle(tr("通道 %1 · %2").arg(channel).arg(draft?tr("补偿曲线预览（未保存）"):tr("已应用补偿曲线")));
  auto* layout=new QVBoxLayout(&dialog);
  layout->addWidget(new CalibrationPlot(points,&dialog),3);
  auto* table=new QTableWidget(points.size(),4,&dialog);
  table->setHorizontalHeaderLabels({tr("参考间距 (m)"),tr("查询距离 (m)"),tr("补偿值 (m)"),tr("来源 / 有效组数")});
  table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
  table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  table->setAlternatingRowColors(true);
  for(int i=0;i<points.size();++i) {
    const auto& k=points.at(i);
    const QStringList cells{QString::number(k.reference,'f',3),QString::number(k.raw,'f',4),QString::number(k.offset,'f',4),k.source};
    for(int j=0;j<cells.size();++j) table->setItem(i,j,new QTableWidgetItem(cells[j]));
  }
  layout->addWidget(table,2);
  layout->addWidget(new QLabel(tr("点间线性插值，范围外使用端点补偿。旧版标定点保留原查询距离。")));
  auto* close=new QDialogButtonBox(QDialogButtonBox::Close);
  QObject::connect(close,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
  layout->addWidget(close);
  dialog.resize(740,540);
  dialog.exec();
}
}
