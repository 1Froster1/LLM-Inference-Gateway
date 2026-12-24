#include <QtWidgets>
#include <QtNetwork>
#include <QtCharts>
#include <algorithm>
#include <cmath>

class Ring : public QWidget {
    QString title_, value_ = "—", note_;
    QColor color_;
    double ratio_ = 0;
public:
    Ring(QString title, QColor color) : title_(title), color_(color) {
        setMinimumSize(140, 112);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    }
    void set(QString value, QString note, double ratio) {
        value_ = value; note_ = note; setAccessibleName(title_); setAccessibleDescription(note_); ratio_ = std::clamp(ratio, 0.0, 1.0); update();
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen); p.setBrush(Qt::white); p.drawRoundedRect(rect().adjusted(2,2,-2,-2),14,14);
        const double diameter = height() < 145 ? 58 : 84;
        const QRectF circle((width()-diameter)/2, 10, diameter, diameter);
        p.setPen(QPen(QColor("#edf1f7"),8)); p.setBrush(Qt::NoBrush); p.drawEllipse(circle);
        p.setPen(QPen(color_,8,Qt::SolidLine,Qt::RoundCap)); p.drawArc(circle,90*16,-int(ratio_*360*16));
        p.setPen(QColor("#172b4d")); p.setFont(QFont("sans-serif",diameter < 80 ? 15 : 19,QFont::Bold));
        p.drawText(circle,Qt::AlignCenter,value_);
        p.setFont(QFont("sans-serif",11,QFont::DemiBold));
        p.drawText(QRect(0,int(diameter)+15,width(),22),Qt::AlignCenter,title_);
        p.setFont(QFont("sans-serif",9)); p.setPen(QColor("#718096"));
        p.drawText(QRect(0,int(diameter)+35,width(),18),Qt::AlignCenter,note_);
    }
};

class Flow : public QWidget {
    QStringList ips_;
    QString backend_ = "vLLM";
    bool healthy_ = false;
public:
    Flow() { setFixedHeight(68); }
    void set(QStringList ips, QString backend, bool healthy) {
        ips_ = ips.mid(0,3); backend_ = backend; healthy_ = healthy; update();
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen); p.setBrush(Qt::white); p.drawRoundedRect(rect().adjusted(2,2,-2,-2),12,12);
        const int cy = height()/2, x1 = width()/6, x2 = width()/2, x3 = width()*5/6;
        p.setPen(QPen(QColor("#c4d4ea"),3)); p.drawLine(x1+75,cy,x2-65,cy); p.drawLine(x2+65,cy,x3-85,cy);
        for(int x : {x2-65,x3-85}) { p.drawLine(x-9,cy-6,x,cy); p.drawLine(x-9,cy+6,x,cy); }
        auto node = [&](int x, QString text, QColor color) {
            QRect r(x-77,cy-25,154,50); p.setPen(Qt::NoPen); p.setBrush(color); p.drawRoundedRect(r,10,10);
            p.setPen(QColor("#243b53")); p.setFont(QFont("sans-serif",10)); p.drawText(r,Qt::AlignCenter,text);
        };
        node(x1,ips_.isEmpty()?"客户端 IP\n等待请求":ips_.join("\n"),QColor("#edf4ff"));
        node(x2,"C++ Gateway",QColor("#e5edff"));
        node(x3,backend_+"\n"+(healthy_?"● 健康":"● 未就绪"),QColor(healthy_?"#e0f5ee":"#fff0df"));
    }
};

struct Plot {
    QLineSeries* series;
    QValueAxis* x;
    QValueAxis* y;
    QChartView* view;
};

class Console : public QMainWindow {
    QNetworkAccessManager network_;
    QTimer timer_;
    QPointer<QNetworkReply> pending_, inference_;
    QLineEdit *url_, *key_, *filter_, *model_;
    QLabel *state_, *footer_, *testState_;
    QPushButton *connect_, *send_, *cancel_;
    QSpinBox *interval_, *maxTokens_;
    QDoubleSpinBox* temperature_;
    QPlainTextEdit *prompt_, *output_;
    Ring *active_, *queue_, *success_, *total_;
    Flow* flow_;
    QTableWidget *table_, *detail_;
    QDockWidget* dock_;
    QJsonArray requests_;
    Plot rate_, latency_, queuePlot_;
    QChart* ipChart_;
    QHorizontalBarSeries* ipSeries_;
    QBarCategoryAxis* ipAxis_;
    QValueAxis* ipValues_;
    QString instance_, selectedId_;
    bool connected_ = false;
    quint64 previousTotal_ = 0;
    qint64 previousTime_ = 0;
    QElapsedTimer timeline_, testClock_;
    QByteArray sseBuffer_;
    qsizetype testBytes_ = 0;
    int generation_ = 0;

    static QString outcome(QString name) {
        static const QMap<QString,QString> names{
            {"completed","已完成"},{"unauthorized","未授权"},{"invalid_request","无效请求"},
            {"queue_full","队列满"},{"queue_timeout","排队超时"},{"total_timeout","总超时"},
            {"first_byte_timeout","首字节超时"},{"client_timeout","客户端超时"},
            {"client_disconnected","客户端断开"},{"upstream_unavailable","上游不可用"},
            {"upstream_error","上游错误"}};
        return names.value(name,name);
    }
    static bool failed(const QJsonObject& r) {
        return r["finished"].toBool() &&
            (r["outcome"].toString() != "completed" || r["status"].toInt() >= 400);
    }
    static QString status(const QJsonObject& r) {
        if (!r["finished"].toBool()) {
            const auto stage = r["stage"].toString();
            return stage=="queued"?"◷ 排队":stage=="running"?"▶ 推理中":"↓ 接收中";
        }
        if (r["status"].toInt()>=400 && r["outcome"].toString()=="completed")
            return QString("● 上游 HTTP %1").arg(r["status"].toInt());
        return (failed(r)?"● ":"✓ ")+outcome(r["outcome"].toString());
    }
    Plot plot(QString title, QColor color) {
        auto* chart = new QChart;
        chart->setTitle(title); chart->legend()->hide(); chart->setBackgroundRoundness(12);
        chart->setMargins(QMargins(0,0,0,0));
        chart->layout()->setContentsMargins(0,0,0,0);chart->setTitleFont(QFont("sans-serif",9));
        auto* series = new QLineSeries; series->setPen(QPen(color,2.5)); chart->addSeries(series);
        auto* x = new QValueAxis; x->setLabelFormat("%.0f"); x->setTitleText(""); x->setLabelsFont(QFont("sans-serif",8)); x->setTickCount(4); x->setRange(0,5);
        auto* y = new QValueAxis; y->setRange(0,1); y->setLabelFormat("%.1f"); y->setLabelsFont(QFont("sans-serif",8)); y->setTickCount(4);
        chart->addAxis(x,Qt::AlignBottom); chart->addAxis(y,Qt::AlignLeft); series->attachAxis(x); series->attachAxis(y);
        auto* view = new QChartView(chart); view->setRenderHint(QPainter::Antialiasing); view->setMinimumHeight(140);
        return {series,x,y,view};
    }
    void append(Plot& plot, double value) {
        const double x = timeline_.elapsed()/60000.0;
        plot.series->append(x,value);
        while(plot.series->count()>1800) plot.series->remove(0);
        double maximum=1;
        for(const auto& point:plot.series->points()) if(point.x()>=x-5) maximum=std::max(maximum,point.y());
        plot.x->setRange(std::max(0.0,x-5),std::max(5.0,x)); plot.y->setRange(0,maximum*1.2);
    }
    bool validateConnection() {
        QString address = url_->text().trimmed();
        if (!address.isEmpty() && !address.contains("://")) address.prepend("http://");
        const QUrl url(address, QUrl::StrictMode);
        QString error;
        if (address.isEmpty()) error = "请填写服务器地址，例如 http://服务器IP:8080";
        else if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https") ||
                 url.host().isEmpty() || !url.userInfo().isEmpty() || url.port(-1) == 0) {
            error = "服务器地址无效，请使用 HTTP(S) 地址和有效端口";
        } else if ((!url.path().isEmpty() && url.path() != "/") || url.hasQuery() || url.hasFragment()) {
            error = "请只填写服务器地址和端口，不要附带接口路径、查询参数或片段";
        } else if (key_->text().trimmed().isEmpty()) error = "请填写 API Key";
        else if (key_->text().trimmed().contains(QRegularExpression("[\\s\\x00-\\x1f\\x7f]"))) {
            error = "API Key 中不能包含空白或控制字符";
        }
        if (!error.isEmpty()) {
            state_->setText("● 配置有误"); state_->setStyleSheet("color:#c05621");
            footer_->setText(error); return false;
        }
        QUrl normalized = url;
        normalized.setPath(QString());
        url_->setText(normalized.toString());
        key_->setText(key_->text().trimmed());
        return true;
    }
    void connectionError(QNetworkReply* reply, int code) {
        QString title, detail;
        if (code == 401 || code == 403) {
            title = "API Key 鉴权失败";
            detail = "HTTP " + QString::number(code) + "：请检查 API Key 是否正确，以及是否有监控权限";
        } else if (code == 404) {
            title = "监控接口不存在（404）";
            detail = "请确认服务器 IP、端口，以及该服务是否提供 /admin/snapshot 监控接口";
        } else if (code != 0 && code != 200) {
            title = "服务返回 HTTP " + QString::number(code);
            detail = code >= 300 && code < 400 ? "监控地址返回重定向，请填写最终网关地址" :
                     "监控服务响应异常，请检查服务器或反向代理状态";
        } else {
            switch (reply->error()) {
                case QNetworkReply::TimeoutError:
                case QNetworkReply::OperationCanceledError:
                    title = "连接超时"; detail = "5 秒内未收到监控响应，请检查网络和服务器负载"; break;
                case QNetworkReply::HostNotFoundError:
                    title = "找不到服务器"; detail = "请检查服务器 IP、域名和 DNS 配置"; break;
                case QNetworkReply::ConnectionRefusedError:
                    title = "连接被拒绝"; detail = "请检查网关是否启动，以及端口和防火墙设置"; break;
                case QNetworkReply::SslHandshakeFailedError:
                    title = "HTTPS 握手失败"; detail = "请检查服务器证书及客户端 TLS 运行库"; break;
                default:
                    title = "连接失败"; detail = reply->errorString(); break;
            }
        }
        state_->setText("● " + title + " · 数据已过期");
        state_->setStyleSheet("color:#c05621"); footer_->setText(detail); previousTime_ = 0;
    }
    QNetworkRequest request(QString path) {
        QUrl base(url_->text().trimmed()); base.setPath(path); base.setQuery(QString()); base.setFragment(QString());
        QNetworkRequest r(base); r.setRawHeader("Authorization",("Bearer "+key_->text()).toUtf8());
        r.setTransferTimeout(5000); r.setAttribute(QNetworkRequest::RedirectPolicyAttribute,QNetworkRequest::ManualRedirectPolicy);
        return r;
    }
    void poll() {
        if (!connected_ || pending_) return;
        const int generation = generation_;
        auto* reply = network_.get(request("/admin/snapshot")); pending_ = reply;
        connect(reply,&QNetworkReply::finished,this,[this,reply,generation] {
            if (pending_==reply) pending_=nullptr;
            if (generation!=generation_) { reply->deleteLater(); return; }
            const auto code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if(reply->error()!=QNetworkReply::NoError || code!=200) {
                connectionError(reply, code);
            } else {
                QJsonParseError error;
                const auto doc=QJsonDocument::fromJson(reply->readAll(),&error);
                if(error.error!=QJsonParseError::NoError || !doc.isObject() || !doc.object()["requests"].isArray()) {
                    state_->setText("● 数据已过期"); state_->setStyleSheet("color:#c05621"); footer_->setText("监控响应格式无效"); previousTime_=0;
                } else updateSnapshot(doc.object());
            }
            reply->deleteLater();
        });
    }
    void updateSnapshot(const QJsonObject& data) {
        if(instance_!=data["instance"].toString()) {
            instance_=data["instance"].toString(); previousTime_=0;
            rate_.series->clear(); latency_.series->clear(); queuePlot_.series->clear(); timeline_.restart(); selectedId_.clear(); dock_->hide();
        }
        const auto counts=data["outcomes"].toObject();
        quint64 total=0; for(auto it=counts.begin();it!=counts.end();++it) total+=quint64(it.value().toDouble());
        const double completed=counts["completed"].toDouble();
        const int active=data["active"].toInt(), depth=data["queue"].toInt(), capacity=data["capacity"].toInt();
        const int maxInflight=data["max_inflight"].toInt();
        active_->set(QString::number(active),maxInflight>0?QString("并发容量 %1").arg(maxInflight):"容量未知",
                     maxInflight>0?double(active)/maxInflight:0);
        queue_->set(QString::number(depth),QString("容量 %1").arg(capacity),capacity?double(depth)/capacity:0);
        success_->set(total?QString::number(100*completed/total,'f',1)+"%":"—","按中继结果统计",total?completed/total:0);
        total_->set(QString::number(total),"网关本次启动累计",total?1:0);
        const auto now=QDateTime::currentMSecsSinceEpoch();
        if(previousTime_ && total>=previousTotal_) append(rate_,double(total-previousTotal_)*1000/(now-previousTime_));
        previousTime_=now; previousTotal_=total;
        append(queuePlot_,depth);
        requests_=data["requests"].toArray();
        QMap<QString,int> ips; double duration=0; int finished=0;
        for(const auto& item:requests_) {
            auto r=item.toObject(); ++ips[r["ip"].toString()];
            if(r["finished"].toBool()) { duration+=r["duration_ms"].toDouble(); ++finished; }
        }
        if(finished) append(latency_,duration/finished);
        QList<QPair<QString,int>> ranked;
        for(auto it=ips.begin();it!=ips.end();++it) ranked.append({it.key(),it.value()});
        std::sort(ranked.begin(),ranked.end(),[](const auto& a,const auto& b){return a.second>b.second;});
        while(ranked.size()>5) ranked.removeLast();
        ipSeries_->clear(); ipAxis_->clear(); QStringList labels;
        auto* set=new QBarSet("近期请求"); set->setColor(QColor("#5c82ef")); int maximum=1;
        for(const auto& ip:ranked) { labels<<ip.first; *set<<ip.second; maximum=std::max(maximum,ip.second); }
        if(labels.isEmpty()) { labels<<"暂无请求"; *set<<0; }
        ipAxis_->append(labels); ipSeries_->append(set); ipValues_->setRange(0,maximum*1.2);
        connect(set,&QBarSet::clicked,this,[this,labels](int index){if(labels[index]!="暂无请求") filter_->setText(labels[index]);});
        const bool healthy=data["health"].toString()=="healthy";
        flow_->set(labels,data["backend"].toString(),healthy);
        state_->setText(QString("● 网关在线    %1 vLLM %2").arg(healthy?"●":"◐",healthy?"健康":"未就绪"));
        state_->setStyleSheet(healthy?"color:#16876b":"color:#c05621");
        footer_->setText(QString("更新 %1  ·  最近 %2 条  ·  IP 为直接连接来源  ·  曲线显示最近 5 分钟")
            .arg(QTime::currentTime().toString("HH:mm:ss")).arg(requests_.size()));
        populate();
    }
    void populate() {
        QSignalBlocker blocker(table_); table_->setUpdatesEnabled(false); table_->setRowCount(0);
        for(const auto& item:requests_) {
            const auto r=item.toObject();
            const auto filter=filter_->text().trimmed();
            if(!filter.isEmpty() && !r["ip"].toString().contains(filter) && r["id"].toString()!=filter) continue;
            const int row=table_->rowCount(); table_->insertRow(row);
            QStringList cells{r["id"].toString(),r["ip"].toString(),QString::number(r["port"].toInt()),
                r["path"].toString(),status(r),r["status"].toInt()?QString::number(r["status"].toInt()):"—",
                QString::number(r["queue_ms"].toDouble()/1000,'f',2)+" s",
                QString::number(r["duration_ms"].toDouble()/1000,'f',2)+" s"};
            for(int col=0;col<cells.size();++col) {
                auto* cell=new QTableWidgetItem(cells[col]); table_->setItem(row,col,cell);
                if(col==4) cell->setForeground(QColor(failed(r)?"#d05252":r["finished"].toBool()?"#16876b":"#4268d0"));
            }
            if(r["id"].toString()==selectedId_) { table_->selectRow(row); showDetails(r); }
        }
        table_->setUpdatesEnabled(true);
    }
    void showDetails(const QJsonObject& r) {
        auto ms=[&](QString field){return QString::number(r[field].toDouble(),'f',0)+" ms";};
        const QList<QPair<QString,QString>> fields{
            {"请求 ID",r["id"].toString()},{"连接 IP",r["ip"].toString()},
            {"源端口",QString::number(r["port"].toInt())},{"方法",r["method"].toString()},
            {"路径",r["path"].toString()},{"状态",status(r)},
            {"HTTP",r["status"].toInt()?QString::number(r["status"].toInt()):"尚未收到"},
            {"到达时间",QDateTime::fromMSecsSinceEpoch(qint64(r["accepted_ms"].toDouble())).toString("yyyy-MM-dd HH:mm:ss.zzz")},
            {"排队时间",ms("queue_ms")},{"总耗时",ms("duration_ms")},
            {"到上游首字节",r["first_byte_ms"].toInt(-1)<0?"—":ms("first_byte_ms")},
            {"上游响应字节",QString::number(r["response_bytes"].toDouble(),'f',0)},
            {"结果",outcome(r["outcome"].toString())}};
        detail_->setRowCount(fields.size()); int row=0;
        for(const auto& field:fields) {detail_->setItem(row,0,new QTableWidgetItem(field.first));detail_->setItem(row++,1,new QTableWidgetItem(field.second));}
    }
    void inference() {
        if(inference_ || model_->text().trimmed().isEmpty() || prompt_->toPlainText().trimmed().isEmpty()) {
            testState_->setText("请填写模型名称与提示词"); return;
        }
        if (!validateConnection()) {testState_->setText("请检查服务器地址和 API Key");return;}
        auto r=request("/v1/chat/completions"); r.setHeader(QNetworkRequest::ContentTypeHeader,"application/json"); r.setTransferTimeout(60000);
        QJsonObject body{{"model",model_->text().trimmed()},{"stream",true},{"temperature",temperature_->value()},
            {"max_tokens",maxTokens_->value()},{"messages",QJsonArray{QJsonObject{{"role","user"},{"content",prompt_->toPlainText()}}}}};
        output_->clear(); sseBuffer_.clear(); testBytes_=0; testClock_.restart(); send_->setEnabled(false); cancel_->setEnabled(true);
        auto* reply=network_.post(r,QJsonDocument(body).toJson(QJsonDocument::Compact)); inference_=reply;
        testState_->setText("请求中…");
        connect(reply,&QNetworkReply::readyRead,this,[this,reply]{
            auto chunk=reply->readAll(); testBytes_+=chunk.size();
            if(testBytes_>2*1024*1024) {reply->abort();testState_->setText("响应超过 2 MiB，已停止");return;}
            sseBuffer_+=chunk;
            if(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()>=400) return;
            int newline;
            while((newline=sseBuffer_.indexOf('\n'))>=0) {
                const auto line=sseBuffer_.left(newline).trimmed(); sseBuffer_.remove(0,newline+1);
                if(!line.startsWith("data:")) continue;
                const auto json=QJsonDocument::fromJson(line.mid(5).trimmed()).object();
                if(json.contains("error")) output_->insertPlainText(QString::fromUtf8(QJsonDocument(json).toJson()));
                const auto choices=json["choices"].toArray(); if(choices.isEmpty()) continue;
                const auto text=choices.first().toObject()["delta"].toObject()["content"].toString();
                output_->moveCursor(QTextCursor::End); output_->insertPlainText(text);
            }
        });
        connect(reply,&QNetworkReply::finished,this,[this,reply]{
            if(!sseBuffer_.trimmed().isEmpty() && !sseBuffer_.trimmed().startsWith("data:")) output_->insertPlainText(QString::fromUtf8(sseBuffer_));
            testState_->setText(QString("HTTP %1 · %2 s · %3").arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt())
                .arg(testClock_.elapsed()/1000.0,0,'f',2).arg(reply->error()==QNetworkReply::NoError?"完成":reply->errorString()));
            inference_=nullptr; send_->setEnabled(true); cancel_->setEnabled(false); reply->deleteLater();
        });
    }
public:
    Console() {
        setWindowTitle("LLM Gateway Console"); setMinimumSize(800,560);
        const auto available=QGuiApplication::primaryScreen()->availableGeometry();
        resize(std::min(1000,available.width()-24),std::min(720,available.height()-40)); timeline_.start();
        setStyleSheet("QMainWindow,QWidget#root{background:#f2f5fa;color:#243b53;} QLabel{color:#243b53;}"
            "QLineEdit,QPlainTextEdit,QSpinBox,QDoubleSpinBox{background:white;border:1px solid #dbe3ef;border-radius:6px;padding:5px;}"
            "QPushButton{background:#e4ebfa;border:0;border-radius:6px;padding:7px 10px;color:#3159b8;}"
            "QPushButton:hover{background:#d1def7;} QPushButton:disabled{color:#99a4b5;}"
            "QTableWidget{background:white;border:0;gridline-color:#edf1f7;selection-background-color:#e3ecff;selection-color:#243b53;}"
            "QHeaderView::section{background:#edf2fa;border:0;padding:8px;} QTabWidget::pane{border:0;}"
            "QTabBar::tab{padding:8px 18px;background:#e8edf6;} QTabBar::tab:selected{background:white;color:#3159b8;}");
        auto* root=new QWidget; root->setObjectName("root"); setCentralWidget(root); auto* layout=new QVBoxLayout(root); layout->setSpacing(6);layout->setContentsMargins(8,8,8,8);
        auto* header=new QHBoxLayout; auto* brand=new QLabel("◈  LLM Gateway"); brand->setFont(QFont("sans-serif",14,QFont::Bold)); header->addWidget(brand); header->addStretch();
        url_=new QLineEdit(QSettings("LLMGateway","Console").value("url",QString()).toString()); url_->setMinimumWidth(180); url_->setPlaceholderText("服务器IP:端口 / https://域名"); url_->setObjectName("serverUrl");
        key_=new QLineEdit; key_->setEchoMode(QLineEdit::Password); key_->setObjectName("apiKey"); key_->setPlaceholderText("API Key（仅本次会话）"); key_->setMinimumWidth(150); key_->setMaximumWidth(200);
        connect_=new QPushButton("连接"); connect_->setObjectName("connectionButton"); header->addWidget(url_);header->addWidget(key_);header->addWidget(connect_);
        auto* fullscreen=new QPushButton("全屏 F11");header->addWidget(fullscreen);layout->addLayout(header);
        auto* toggleFullscreen=new QAction(this);toggleFullscreen->setShortcut(QKeySequence(Qt::Key_F11));addAction(toggleFullscreen);
        connect(toggleFullscreen,&QAction::triggered,this,[this]{if(isFullScreen())showNormal();else showFullScreen();});
        connect(fullscreen,&QPushButton::clicked,toggleFullscreen,&QAction::trigger);
        auto* escape=new QShortcut(QKeySequence(Qt::Key_Escape),this);
        connect(escape,&QShortcut::activated,this,[this]{if(isFullScreen())showNormal();});
        connect(toggleFullscreen,&QAction::triggered,this,[this,fullscreen]{fullscreen->setText(isFullScreen()?"退出全屏":"全屏 F11");});
        connect(escape,&QShortcut::activated,this,[fullscreen]{fullscreen->setText("全屏 F11");});
        auto* statusRow=new QHBoxLayout; state_=new QLabel("● 未连接"); state_->setObjectName("connectionStatus");statusRow->addWidget(state_);statusRow->addStretch();statusRow->addWidget(new QLabel("刷新 / 秒"));
        interval_=new QSpinBox;interval_->setRange(1,30);interval_->setValue(QSettings("LLMGateway","Console").value("refreshSeconds",2).toInt()); interval_->setObjectName("refreshSeconds");statusRow->addWidget(interval_);layout->addLayout(statusRow);
        auto* tabs=new QTabWidget;layout->addWidget(tabs,1);
        auto* overview=new QWidget;auto* dashboard=new QVBoxLayout(overview);dashboard->setContentsMargins(0,6,0,0);dashboard->setSpacing(6);
        auto* cards=new QHBoxLayout;active_=new Ring("活跃请求",QColor("#557bea")); active_->setObjectName("activeRequests");queue_=new Ring("排队请求",QColor("#e9a23b"));
        success_=new Ring("中继完成率",QColor("#20a486"));total_=new Ring("累计请求",QColor("#9271d9"));
        for(auto* card:{active_,queue_,success_,total_}) cards->addWidget(card);
        for(auto* card:{active_,queue_,success_,total_}) card->setFixedHeight(112);
        dashboard->addLayout(cards);
        flow_=new Flow;dashboard->addWidget(flow_);
        auto* charts=new QHBoxLayout; rate_=plot("请求完成速率 / req·s⁻¹",QColor("#557bea"));latency_=plot("近期平均耗时 / ms",QColor("#20a486"));
        queuePlot_=plot("队列深度 / 请求数",QColor("#e9a23b"));
        auto* trendTabs=new QTabWidget;trendTabs->addTab(rate_.view,"请求速率");trendTabs->addTab(queuePlot_.view,"队列变化");
        trendTabs->setFixedHeight(190);trendTabs->setMinimumWidth(200);trendTabs->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
        latency_.view->setFixedHeight(190);latency_.view->setMinimumWidth(200);
        charts->addWidget(trendTabs,1);charts->addWidget(latency_.view,1);
        ipChart_=new QChart;ipChart_->setTitle("来源 IP · 近期排行");ipChart_->legend()->hide();ipChart_->setBackgroundRoundness(12);
        ipSeries_=new QHorizontalBarSeries;ipChart_->addSeries(ipSeries_);ipAxis_=new QBarCategoryAxis;ipValues_=new QValueAxis;
        ipValues_->setRange(0,1);ipValues_->setLabelFormat("%.0f");ipChart_->addAxis(ipAxis_,Qt::AlignLeft);ipChart_->addAxis(ipValues_,Qt::AlignBottom);
        ipSeries_->attachAxis(ipAxis_);ipSeries_->attachAxis(ipValues_);auto* ipView=new QChartView(ipChart_);ipView->setFixedHeight(190);ipView->setMinimumWidth(200);ipView->setRenderHint(QPainter::Antialiasing);ipView->setToolTip("最近 500 条记录内的来源 IP 排行，点击柱条筛选请求");charts->addWidget(ipView,1);
        dashboard->addLayout(charts);
        auto* tools=new QHBoxLayout;tools->addWidget(new QLabel("实时请求"));tools->addStretch();filter_=new QLineEdit;filter_->setPlaceholderText("筛选 IP / 请求 ID");filter_->setClearButtonEnabled(true);filter_->setMaximumWidth(280);tools->addWidget(filter_);dashboard->addLayout(tools);
        table_=new QTableWidget(0,8);table_->setHorizontalHeaderLabels({"ID","来源 IP","端口","接口","状态","HTTP","排队","耗时"});
        table_->setMinimumHeight(120);
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);table_->setSelectionMode(QAbstractItemView::SingleSelection);table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->verticalHeader()->hide();table_->setAlternatingRowColors(true);table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);table_->horizontalHeader()->setSectionResizeMode(3,QHeaderView::Stretch);
        dashboard->addWidget(table_,1);
        auto* scroll=new QScrollArea;scroll->setWidgetResizable(true);scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);scroll->setWidget(overview);tabs->addTab(scroll,"◉  监控概览");
        auto* test=new QWidget;auto* testLayout=new QHBoxLayout(test);auto* inputs=new QVBoxLayout;auto* form=new QFormLayout;
        model_=new QLineEdit;model_->setPlaceholderText("vLLM 中实际加载的模型名称");form->addRow("模型",model_);
        temperature_=new QDoubleSpinBox;temperature_->setRange(0,2);temperature_->setValue(0.7);temperature_->setSingleStep(0.1);form->addRow("Temperature",temperature_);
        maxTokens_=new QSpinBox;maxTokens_->setRange(1,32768);maxTokens_->setValue(256);form->addRow("Max tokens",maxTokens_);inputs->addLayout(form);
        prompt_=new QPlainTextEdit;prompt_->setPlaceholderText("输入提示词…");inputs->addWidget(prompt_,1);auto* buttons=new QHBoxLayout;
        send_=new QPushButton("▶ 发送");cancel_=new QPushButton("■ 停止");cancel_->setEnabled(false);buttons->addWidget(send_);buttons->addWidget(cancel_);inputs->addLayout(buttons);
        auto* hint=new QLabel("流式请求 · 占用正常推理槽位\n停止将断开客户端连接");inputs->addWidget(hint);testLayout->addLayout(inputs,1);
        auto* outputs=new QVBoxLayout;output_=new QPlainTextEdit;output_->setReadOnly(true);output_->setPlaceholderText("流式响应");outputs->addWidget(output_,1);testState_=new QLabel("就绪");outputs->addWidget(testState_);testLayout->addLayout(outputs,2);tabs->addTab(test,"▷  推理测试");
        footer_=new QLabel("填入服务器地址与 API Key 后连接 · API Key 仅保留在本次会话"); footer_->setObjectName("connectionMessage"); footer_->setWordWrap(true); footer_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);layout->addWidget(footer_);
        dock_=new QDockWidget("请求详情",this);detail_=new QTableWidget(0,2);detail_->setHorizontalHeaderLabels({"字段","值"});detail_->setEditTriggers(QAbstractItemView::NoEditTriggers);detail_->verticalHeader()->hide();
        detail_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);detail_->horizontalHeader()->setStretchLastSection(true);detail_->setMinimumWidth(300);dock_->setWidget(detail_);addDockWidget(Qt::RightDockWidgetArea,dock_);dock_->hide();
        connect(table_,&QTableWidget::cellClicked,this,[this](int row,int){selectedId_=table_->item(row,0)->text();for(const auto& v:requests_) if(v.toObject()["id"].toString()==selectedId_) {showDetails(v.toObject());presentDetails();break;}});
        connect(filter_,&QLineEdit::textChanged,this,[this]{populate();});
        connect(&timer_,&QTimer::timeout,this,[this]{poll();});
        connect(interval_,qOverload<int>(&QSpinBox::valueChanged),this,[this](int n){QSettings("LLMGateway","Console").setValue("refreshSeconds",n);if(connected_)timer_.start(n*1000);});
        connect(connect_,&QPushButton::clicked,this,[this]{
            if(connected_) {
                connected_=false;++generation_;timer_.stop();if(pending_)pending_->abort();pending_=nullptr;previousTime_=0;
                connect_->setText("连接");state_->setText("● 已断开 · 数据已过期");url_->setEnabled(true);key_->setEnabled(true);return;
            }
            if (!validateConnection()) return;
            QSettings("LLMGateway","Console").setValue("url",url_->text().trimmed());connected_=true;++generation_;connect_->setText("断开");
            url_->setEnabled(false);key_->setEnabled(false);state_->setText("◐ 连接中…");timer_.start(interval_->value()*1000);poll();
        });
        connect(send_,&QPushButton::clicked,this,[this]{inference();});connect(cancel_,&QPushButton::clicked,this,[this]{if(inference_)inference_->abort();});
    }
    void configure(QString url, bool autoConnect) {
        if(!url.isEmpty()) url_->setText(url);
        if(autoConnect) {key_->setText(qEnvironmentVariable("LLM_GATEWAY_MONITOR_KEY"));connect_->click();}
    }
    void presentDetails() {
        if(width()<1200) {
            dock_->setFloating(true);dock_->resize(380,480);
            dock_->move(frameGeometry().center()-QPoint(190,240));
        } else dock_->setFloating(false);
        dock_->show();dock_->raise();
    }
    void openLatestDetails() {
        if(table_->rowCount()) {selectedId_=table_->item(0,0)->text();populate();presentDetails();}
    }
};

#ifndef GATEWAY_CONSOLE_NO_MAIN
int main(int argc,char** argv) {
    QApplication app(argc,argv); app.setApplicationName("LLM Gateway Console"); app.setFont(QFont("sans-serif",10));
    Console console;console.show();
    const auto args=app.arguments();const int screenshot=args.indexOf("--screenshot");
    const int sizeArg=args.indexOf("--window-size");
    if(sizeArg>=0 && sizeArg+1<args.size()) {
        const auto dimensions=args[sizeArg+1].split('x');
        if(dimensions.size()==2) console.resize(std::clamp(dimensions[0].toInt(),800,3840),std::clamp(dimensions[1].toInt(),560,2160));
    }
    if(args.contains("--fullscreen"))console.showFullScreen();
    const int url=args.indexOf("--url");console.configure(url>=0 && url+1<args.size()?args[url+1]:QString(),args.contains("--connect"));
    const int delay=args.indexOf("--screenshot-delay");
    const int wait=delay>=0 && delay+1<args.size()?std::clamp(args[delay+1].toInt(),700,60000):700;
    if(args.contains("--details")) QTimer::singleShot(std::max(500,wait-200),&console,[&]{console.openLatestDetails();});
    if(screenshot>=0 && screenshot+1<args.size()) QTimer::singleShot(wait,&app,[&]{app.exit(console.grab().save(args[screenshot+1])?0:1);});
    return app.exec();
}

#endif
