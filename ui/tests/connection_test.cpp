#define GATEWAY_CONSOLE_NO_MAIN
#include "../console.cpp"
#include <QtTest>

class MockMonitor : public QTcpServer {
public:
    int statusCode = 200;
    bool silent = false;
    bool authenticated = false;
    MockMonitor() {
        connect(this,&QTcpServer::newConnection,this,[this]{
            while(hasPendingConnections()) {
                auto* socket=nextPendingConnection();
                connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
                connect(socket,&QTcpSocket::readyRead,socket,[this,socket,bytes=QByteArray(),sent=false]() mutable {
                    bytes+=socket->readAll();
                    if(sent || !bytes.contains("\r\n\r\n")) return;
                    sent=true;
                    authenticated=bytes.toLower().contains("authorization: bearer test-secret\r\n");
                    if(silent) return;
                    const QByteArray body=statusCode==200?
                        R"({"instance":"fixture","backend":"127.0.0.1:8000","health":"healthy","active":2,"max_inflight":3,"queue":5,"capacity":30,"outcomes":{"completed":8,"unauthorized":2},"requests":[]})":
                        R"({"error":"test response"})";
                    const QByteArray response="HTTP/1.1 "+QByteArray::number(statusCode)+" Test\r\nContent-Type: application/json\r\nContent-Length: "+QByteArray::number(body.size())+"\r\nConnection: close\r\n\r\n"+body;
                    socket->write(response);socket->disconnectFromHost();
                });
            }
        });
        if(!listen(QHostAddress::LocalHost,0)) qFatal("Cannot start mock monitor");
    }
    QString address() const {return QString("127.0.0.1:%1").arg(serverPort());}
};

class ConnectionTest : public QObject {
    Q_OBJECT
    QTemporaryDir settings_;
    static QLineEdit* address(Console& c){return c.findChild<QLineEdit*>("serverUrl");}
    static QLineEdit* key(Console& c){return c.findChild<QLineEdit*>("apiKey");}
    static QLabel* state(Console& c){return c.findChild<QLabel*>("connectionStatus");}
    static void connectTo(Console& c, const QString& url) {
        address(c)->setText(url);key(c)->setText(" test-secret ");
        c.findChild<QPushButton*>("connectionButton")->click();
    }
private slots:
    void initTestCase() {
        QVERIFY(settings_.isValid());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,settings_.path());
    }
    void init() {QSettings("LLMGateway","Console").clear();}
    void firstLaunchAndValidation() {
        Console c;
        QVERIFY(address(c)->text().isEmpty());QVERIFY(key(c)->text().isEmpty());
        connectTo(c,"");QVERIFY(state(c)->text().contains("配置有误"));
        connectTo(c,"http://127.0.0.1:8080/wrong-path");QVERIFY(state(c)->text().contains("配置有误"));
        connectTo(c,"http://127.0.0.1:99999");QVERIFY(state(c)->text().contains("配置有误"));
        key(c)->setText("bad\nkey");address(c)->setText("http://127.0.0.1:8080");
        c.findChild<QPushButton*>("connectionButton")->click();
        QVERIFY(c.findChild<QLabel*>("connectionMessage")->text().contains("控制字符"));
    }
    void connectsAndPersistsOnlyPreferences() {
        MockMonitor server;
        {
            Console c;
            c.findChild<QSpinBox*>("refreshSeconds")->setValue(7);
            connectTo(c,server.address());
            QTRY_VERIFY(state(c)->text().contains("网关在线"));
            QVERIFY(server.authenticated);
            QCOMPARE(address(c)->text(),"http://"+server.address());
            QCOMPARE(c.findChild<QWidget*>("activeRequests")->accessibleDescription(),QString("并发容量 3"));
            QSettings saved("LLMGateway","Console");saved.sync();
            QCOMPARE(saved.value("refreshSeconds").toInt(),7);
            for(const auto& name:saved.allKeys()) {
                QVERIFY(!name.contains("key",Qt::CaseInsensitive));
                QVERIFY(!saved.value(name).toString().contains("test-secret"));
            }
        }
        Console reopened;
        QCOMPARE(address(reopened)->text(),"http://"+server.address());
        QCOMPARE(reopened.findChild<QSpinBox*>("refreshSeconds")->value(),7);
        QVERIFY(key(reopened)->text().isEmpty());
    }
    void httpErrors_data() {
        QTest::addColumn<int>("code");QTest::addColumn<QString>("expected");
        QTest::newRow("unauthorized")<<401<<QString("鉴权失败");
        QTest::newRow("forbidden")<<403<<QString("鉴权失败");
        QTest::newRow("missing-interface")<<404<<QString("监控接口不存在");
        QTest::newRow("upstream-error")<<503<<QString("HTTP 503");
        QTest::newRow("redirect")<<302<<QString("HTTP 302");
    }
    void httpErrors() {
        QFETCH(int,code);QFETCH(QString,expected);
        MockMonitor server;server.statusCode=code;
        Console c;connectTo(c,server.address());
        QTRY_VERIFY(state(c)->text().contains(expected));
        QVERIFY(!state(c)->text().contains("旧版"));
    }
    void connectionRefused() {
        QTcpServer temporary;QVERIFY(temporary.listen(QHostAddress::LocalHost,0));
        const auto port=temporary.serverPort();temporary.close();
        Console c;connectTo(c,QString("127.0.0.1:%1").arg(port));
        QTRY_VERIFY(state(c)->text().contains("连接被拒绝"));
    }
    void requestTimeout() {
        MockMonitor server;server.silent=true;
        Console c;connectTo(c,server.address());
        QTRY_VERIFY_WITH_TIMEOUT(state(c)->text().contains("连接超时"),8000);
    }
};

QTEST_MAIN(ConnectionTest)
#include "connection_test.moc"
