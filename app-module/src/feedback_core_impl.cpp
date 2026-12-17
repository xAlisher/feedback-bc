#include "feedback_core_impl.h"

#include "FeedbackEngine.h"
#include "FeedbackPow.h"
#include "logos_caller.h"  // logos::currentCaller()
#include "logos_sdk.h"  // generated: modules().delivery_module / rln_module (Qt-typed)

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QMetaObject>
#include <QMutex>
#include <QObject>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QThread>
#include <QTimer>

#include <sodium.h>

#include <functional>

using fbengine::Answer;

namespace {

// Desk X25519 public key (seal target). Rotation = rebuild feedback_core with a new key and ship it.
// The matching private key lives only on the Feedback Desk host.
const char* const kDeskPubKeyHex = "b91c2bae485bfe8d12caf0ba6c3a8449b17f8b236d2f99405cd5073ec958ef7c";

// delivery_module's calls are local; rln_module answers within 90 s (wire-binding.md "Time budgets").
const Timeout kDeliveryTimeout{15 * 1000};
const Timeout kRlnTimeout{95 * 1000};

QString callError(const logos::CallError& e)
{
    return QString::fromStdString(e.message.empty() ? e.code : e.message);
}

Answer fromResult(const logos::AsyncResult<LogosResult>& r)
{
    if (!r.ok()) return {false, {}, callError(r.error)};
    if (!r.value.success) {
        const QString e = r.value.error.toString();
        return {false, r.value.value, e.isEmpty() ? QStringLiteral("refused") : e};
    }
    return {true, r.value.value, {}};
}

Answer fromText(const logos::AsyncResult<QString>& r)
{
    if (!r.ok()) return {false, {}, callError(r.error)};
    return {true, r.value, {}};
}

// The caller of the API call running on this thread, as the host resolved it from the token the
// caller presented (logos::currentCaller(), logos-cpp-sdk logos_caller.h). Unknown outside a dispatch.
fblogic::Caller callerOfThisDispatch()
{
    const logos::LogosCaller& c = logos::currentCaller();
    switch (c.kind) {
    case logos::CallerKind::Host: return {QStringLiteral("host"), {}};
    case logos::CallerKind::Module: return {QStringLiteral("module"), QString::fromStdString(c.name)};
    case logos::CallerKind::Derived: return {QStringLiteral("derived"), {}};
    case logos::CallerKind::Operator: return {QStringLiteral("operator"), QString::fromStdString(c.name)};
    case logos::CallerKind::Unknown: break;
    }
    return {QStringLiteral("unknown"), {}};
}

std::string toStd(const QJsonObject& o)
{
    return QJsonDocument(o).toJson(QJsonDocument::Compact).toStdString();
}

}  // namespace

// The real Ports: typed calls to delivery_module and rln_module, every answer handed back on the
// module's own thread, so the engine is only ever touched from there.
struct FeedbackCoreImpl::Runtime : public fbengine::Ports {
    FeedbackCoreImpl* self;
    QObject anchor;  // lives on the module thread: timers and answers run there
    fbengine::Engine engine{*this};
    QTimer* deliveryTimer = new QTimer(&anchor);  // children of anchor: they move with it
    QTimer* rlnTimer = new QTimer(&anchor);
    QTimer* queueTimer = new QTimer(&anchor);
    QString statePath;
    bool sodiumReady = false;
    QMutex powMutex;
    feedbackpow::Caps caps;  // verifier caps, in memory

    explicit Runtime(FeedbackCoreImpl* s)
        : self(s)
    {
        sodiumReady = sodium_init() >= 0;  // 0 ok, 1 already initialized, -1 failed
    }

    LogosModules& m() { return self->modules(); }

    // Hand a reply to the engine on the module thread.
    Reply onAnchor(Reply reply)
    {
        return [this, reply](const Answer& a) {
            if (QThread::currentThread() == anchor.thread()) reply(a);
            else QMetaObject::invokeMethod(&anchor, [reply, a] { reply(a); }, Qt::QueuedConnection);
        };
    }

    // delivery_module
    void createNode(const QString& config, Reply reply) override
    {
        auto r = onAnchor(reply);
        m().delivery_module.createNodeAsyncResult(config, [r](logos::AsyncResult<LogosResult> x) { r(fromResult(x)); },
                                                  kDeliveryTimeout);
    }
    void start(Reply reply) override
    {
        auto r = onAnchor([reply](const Answer& a) {
            if (!a.ok) qWarning().noquote() << "[feedback_core] delivery_module.start:" << a.error;
            reply(a);
        });
        m().delivery_module.startAsyncResult([r](logos::AsyncResult<LogosResult> x) { r(fromResult(x)); },
                                             kDeliveryTimeout);
    }
    void connectionStatus(Reply reply) override
    {
        auto r = onAnchor(reply);
        m().delivery_module.getConnectionStatusAsyncResult(
            [r](logos::AsyncResult<LogosResult> x) { r(fromResult(x)); }, kDeliveryTimeout);
    }
    void rlnState(Reply reply) override
    {
        auto r = onAnchor(reply);
        m().delivery_module.rlnStateAsyncResult([r](logos::AsyncResult<LogosResult> x) { r(fromResult(x)); },
                                                kDeliveryTimeout);
    }
    void nodeInfo(const QString& id, Reply reply) override
    {
        auto r = onAnchor(reply);
        m().delivery_module.getNodeInfoAsyncResult(id, [r](logos::AsyncResult<LogosResult> x) { r(fromResult(x)); },
                                                   kDeliveryTimeout);
    }
    void send(const QString& topic, const QByteArray& payload, Reply reply) override
    {
        auto r = onAnchor(reply);
        m().delivery_module.sendAsyncResult(topic, payload,
                                            [r](logos::AsyncResult<LogosResult> x) { r(fromResult(x)); },
                                            kDeliveryTimeout);
    }
    // rln_module
    void membershipState(const QString& registryId, const QString& rlnIdentifier, Reply reply) override
    {
        auto r = onAnchor(reply);
        m().rln_module.get_membership_stateAsyncResult(registryId, rlnIdentifier,
                                                       [r](logos::AsyncResult<QString> x) { r(fromText(x)); },
                                                       kRlnTimeout);
    }
    void registerMembership(const QString& registryId, const QString& rlnIdentifier, const QString& optionsJson,
                            Reply reply) override
    {
        auto r = onAnchor(reply);
        m().rln_module.register_membershipAsyncResult(registryId, rlnIdentifier, optionsJson,
                                                      [r](logos::AsyncResult<QString> x) { r(fromText(x)); },
                                                      kRlnTimeout);
    }

    QByteArray seal(const QByteArray& plaintext, QString* error) override
    {
        if (!sodiumReady) {
            *error = QStringLiteral("libsodium not initialized");
            return {};
        }
        const QByteArray pk = QByteArray::fromHex(QByteArray(kDeskPubKeyHex));
        if (pk.size() != crypto_box_PUBLICKEYBYTES || plaintext.isEmpty()) {
            *error = QStringLiteral("bad key or empty payload");
            return {};
        }
        QByteArray c(plaintext.size() + static_cast<int>(crypto_box_SEALBYTES), Qt::Uninitialized);
        if (crypto_box_seal(reinterpret_cast<unsigned char*>(c.data()),
                            reinterpret_cast<const unsigned char*>(plaintext.constData()),
                            static_cast<unsigned long long>(plaintext.size()),
                            reinterpret_cast<const unsigned char*>(pk.constData()))
            != 0) {
            *error = QStringLiteral("seal failed");
            return {};
        }
        return c;
    }

    QString loadState() override
    {
        QFile f(statePath);
        if (statePath.isEmpty() || !f.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(f.readAll());
    }
    void saveState(const QString& json) override
    {
        if (statePath.isEmpty()) return;  // no data folder: the queue lives as long as the module
        QSaveFile f(statePath);
        if (f.open(QIODevice::WriteOnly)) {
            f.write(json.toUtf8());
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            f.commit();
        }
    }
    qint64 nowMs() override { return QDateTime::currentMSecsSinceEpoch(); }
    quint32 random() override { return QRandomGenerator::system()->generate(); }

    // Run on the module thread and wait, for the API methods.
    void onThread(const std::function<void()>& fn)
    {
        if (QThread::currentThread() == anchor.thread()) fn();
        else QMetaObject::invokeMethod(&anchor, fn, Qt::BlockingQueuedConnection);
    }
};

FeedbackCoreImpl::FeedbackCoreImpl()
    : m_rt(std::make_unique<Runtime>(this))
{
}

FeedbackCoreImpl::~FeedbackCoreImpl() = default;

void FeedbackCoreImpl::onContextReady()
{
    Runtime* rt = m_rt.get();
    const QString dir = QString::fromStdString(instancePersistencePath());
    if (!dir.isEmpty() && QDir().mkpath(dir)) rt->statePath = QDir(dir).filePath(QStringLiteral("feedback_core_state.json"));
    else qWarning() << "[feedback_core] no data folder: queued feedback is kept in memory only";

    rt->engine.onStatusChanged = [this](const QJsonObject& s) {
        static QString lastLine;
        const QString line = QStringLiteral("network=%1 connection=%2 rln=%3 desk=%4 queued=%5 sending=%6 unconfirmed=%7")
                                 .arg(s.value("network").toString(), s.value("connection").toString(),
                                      s.value("rln").toString(), s.value("desk").toObject().value("state").toString())
                                 .arg(s.value("queued").toInt())
                                 .arg(s.value("sending").toInt())
                                 .arg(s.value("unconfirmed").toInt());
        if (line != lastLine) qInfo().noquote() << "[feedback_core]" << line;
        lastLine = line;
        status_changed(toStd(s));
    };
    rt->engine.onSent = [this](const QString& id) {
        qInfo().noquote() << "[feedback_core] sent" << id << "(delivery confirmed)";
        sent(id.toStdString());
    };
    rt->engine.onFailed = [this](const QString& id, const QString& why) {
        qInfo().noquote() << "[feedback_core] not sent yet" << id << ":" << why;
        failed(id.toStdString(), why.toStdString());
    };

    // delivery_module's per-message outcome (0.4: data[0] is the message hash send() returned).
    auto post = [rt](std::function<void()> fn) {
        QMetaObject::invokeMethod(&rt->anchor, std::move(fn), Qt::QueuedConnection);
    };
    modules().delivery_module.onMessagePropagated(
        [rt, post](const QString& hash, qlonglong) { post([rt, hash] { rt->engine.messageConfirmed(hash); }); });
    modules().delivery_module.onMessageSent(
        [rt, post](const QString& hash, qlonglong) { post([rt, hash] { rt->engine.messageConfirmed(hash); }); });
    modules().delivery_module.onMessageError([rt, post](const QString& hash, const QString& kind, const QString& error, qlonglong) {
        post([rt, hash, kind, error] { rt->engine.messageError(hash, kind, error); });
    });

    QObject::connect(rt->deliveryTimer, &QTimer::timeout, &rt->anchor, [rt] { rt->engine.pollDelivery(); });
    QObject::connect(rt->rlnTimer, &QTimer::timeout, &rt->anchor, [rt] { rt->engine.pollRln(); });
    QObject::connect(rt->queueTimer, &QTimer::timeout, &rt->anchor, [rt] { rt->engine.housekeeping(); });
    // The engine, its timers and every answer live on the host's event-loop thread.
    if (QCoreApplication::instance() && rt->anchor.thread() != QCoreApplication::instance()->thread())
        rt->anchor.moveToThread(QCoreApplication::instance()->thread());
    QMetaObject::invokeMethod(&rt->anchor, [rt] {
        rt->deliveryTimer->start(1500);
        rt->rlnTimer->start(10000);
        rt->queueTimer->start(4000);
        rt->engine.startUp();
        qInfo().noquote() << "[feedback_core] 0.3.0 ready; sodium" << (rt->sodiumReady ? "ok" : "FAILED");
    }, Qt::QueuedConnection);
}

std::string FeedbackCoreImpl::status()
{
    std::string out;
    m_rt->onThread([&] { out = toStd(m_rt->engine.status()); });
    return out;
}

std::string FeedbackCoreImpl::submit(const std::string& form_json)
{
    std::string out;
    m_rt->onThread([&] { out = toStd(m_rt->engine.submit(QString::fromStdString(form_json))); });
    return out;
}

std::string FeedbackCoreImpl::ask_desk_for_membership()
{
    // Who is calling, read here: it is only valid on the dispatching thread, during the dispatch.
    const fblogic::Caller caller = callerOfThisDispatch();
    std::string out;
    m_rt->onThread([&] {
        const QJsonObject r = m_rt->engine.askDesk(caller);
        if (r.value("ok").toBool())
            qInfo().noquote() << "[feedback_core] asking the Feedback Desk allocator for a messaging membership";
        else
            qInfo().noquote() << "[feedback_core] ask_desk_for_membership refused:" << r.value("error").toString()
                              << "caller=" + fblogic::describe(caller);
        out = toStd(r);
    });
    return out;
}

std::string FeedbackCoreImpl::produce_auth(const std::string& request_json)
{
    return toStd(feedbackpow::produce(QString::fromStdString(request_json)));
}

std::string FeedbackCoreImpl::verify_auth(const std::string& request_json)
{
    QMutexLocker lock(&m_rt->powMutex);
    const QJsonObject v = feedbackpow::verify(QString::fromStdString(request_json), m_rt->caps);
    qInfo().noquote() << "feedback_core verify_auth:"
                      << (v.contains("error") ? QStringLiteral("error ") + v.value("error").toString()
                          : v.value("ok").toBool() ? QStringLiteral("accept peer=") + v.value("identity").toString()
                                                   : QStringLiteral("refuse ") + v.value("reason").toString());
    return toStd(v);
}
