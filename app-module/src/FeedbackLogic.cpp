#include "FeedbackLogic.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

namespace fblogic {

namespace {

QJsonObject parseObject(const QString& text, bool* ok = nullptr)
{
    QJsonParseError e{};
    const QJsonDocument d = QJsonDocument::fromJson(text.toUtf8(), &e);
    const bool good = e.error == QJsonParseError::NoError && d.isObject();
    if (ok) *ok = good;
    return good ? d.object() : QJsonObject();
}

QString str(const QJsonObject& o, const char* key)
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isString() ? v.toString() : QString();
}

// ---- ENR: base64url + a minimal RLP reader ----
const QString kB64 = QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");

bool b64urlBytes(QString s, QByteArray* out)
{
    s.replace('-', '+').replace('_', '/');
    while (s.endsWith('=')) s.chop(1);
    quint32 val = 0;
    int bits = 0;
    out->clear();
    for (const QChar ch : s) {
        const int c = kB64.indexOf(ch);
        if (c < 0) return false;
        val = (val << 6) | static_cast<quint32>(c);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out->append(static_cast<char>((val >> bits) & 0xff));
        }
    }
    return true;
}

quint64 num(const QByteArray& b)
{
    quint64 n = 0;
    for (const char c : b) n = n * 256 + static_cast<quint8>(c);
    return n;
}

struct Rlp {
    bool list = false;
    QByteArray bytes;
    QList<Rlp> items;
};

// Reads one item at i; returns the next index, or -1 when the data is malformed.
int rlp(const QByteArray& d, int i, Rlp* out, int depth = 0)
{
    if (i < 0 || i >= d.size() || depth > 8) return -1;
    const quint8 p = static_cast<quint8>(d[i]);
    if (p < 0x80) {
        out->bytes = d.mid(i, 1);
        return i + 1;
    }
    if (p < 0xb8) {
        const int l = p - 0x80;
        if (i + 1 + l > d.size()) return -1;
        out->bytes = d.mid(i + 1, l);
        return i + 1 + l;
    }
    if (p < 0xc0) {
        const int ll = p - 0xb7;
        const quint64 l = num(d.mid(i + 1, ll));
        const qint64 s = i + 1 + ll;
        if (l > static_cast<quint64>(d.size()) || s + static_cast<qint64>(l) > d.size()) return -1;
        out->bytes = d.mid(static_cast<int>(s), static_cast<int>(l));
        return static_cast<int>(s + static_cast<qint64>(l));
    }
    out->list = true;
    qint64 len, start;
    if (p < 0xf8) {
        len = p - 0xc0;
        start = i + 1;
    } else {
        const int ll = p - 0xf7;
        const quint64 l = num(d.mid(i + 1, ll));
        if (l > static_cast<quint64>(d.size())) return -1;
        len = static_cast<qint64>(l);
        start = i + 1 + ll;
    }
    if (start + len > d.size()) return -1;
    int j = static_cast<int>(start);
    while (j < start + len) {
        Rlp item;
        j = rlp(d, j, &item, depth + 1);
        if (j < 0) return -1;
        out->items.append(item);
    }
    return static_cast<int>(start + len);
}

const char kRefAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";  // no ambiguous 0/O/1/I

const QSet<QString>& formFields()
{
    static const QSet<QString> f{QStringLiteral("kind"),    QStringLiteral("title"),
                                 QStringLiteral("topic"),   QStringLiteral("message"),
                                 QStringLiteral("answers"), QStringLiteral("public_share"),
                                 QStringLiteral("build")};
    return f;
}

}  // namespace

const QStringList& topics()
{
    static const QStringList t{QStringLiteral("home"),      QStringLiteral("app"),
                               QStringLiteral("package-manager"), QStringLiteral("node"),
                               QStringLiteral("wallet"),    QStringLiteral("delivery"),
                               QStringLiteral("messaging"), QStringLiteral("onboarding"),
                               QStringLiteral("other")};
    return t;
}

// ---- the node ----

QString nodeConfig()
{
    // delivery_module >= 0.4: the plain logos.test preset carries the redeployed v0.4 fleet and turns
    // relay + Mix RLN on. rln_module gets the node a membership from the network's allocator by
    // itself; until then delivery refuses or fails a send, which waits in the queue.
    const QJsonObject c{{QStringLiteral("logLevel"), QStringLiteral("ERROR")},
                        {QStringLiteral("mode"), QStringLiteral("Core")},
                        {QStringLiteral("relay"), true},
                        {QStringLiteral("tcpPort"), 0},
                        {QStringLiteral("discv5UdpPort"), 0},
                        {QStringLiteral("preset"), QStringLiteral("logos.test")}};
    return QString::fromUtf8(QJsonDocument(c).toJson(QJsonDocument::Compact));
}

bool isAlreadyInitialized(const QString& error)
{
    return error.contains(QLatin1String("already initialized"), Qt::CaseInsensitive);
}

int clusterFromEnr(const QString& enr)
{
    if (!enr.startsWith(QLatin1String("enr:"))) return -1;
    QByteArray bytes;
    if (!b64urlBytes(enr.mid(4), &bytes)) return -1;
    Rlp rec;
    if (rlp(bytes, 0, &rec) < 0 || !rec.list) return -1;
    for (int k = 2; k + 1 < rec.items.size(); k += 2) {
        if (rec.items[k].bytes == "rs") {
            const QByteArray rs = rec.items[k + 1].bytes;
            return rs.size() >= 2 ? static_cast<int>(num(rs.left(2))) : -1;
        }
    }
    return -1;
}

QString rlnStateName(const QVariant& value)
{
    return str(stateObject(value), "state");
}

bool isConnected(const QString& s)
{
    return s.contains(QLatin1String("Connected")) && !s.contains(QLatin1String("Disconnected"));
}

QString classify(const NodeFacts& f)
{
    if (f.noAnswer) return QStringLiteral("unreachable");
    if (f.cluster < 0) return QStringLiteral("checking");
    if (f.cluster != kTestnetCluster) return QStringLiteral("wrongNetwork");
    return QStringLiteral("ok");
}

bool canSend(const QString& network) { return network == QLatin1String("ok"); }

bool isLoop(const QString& advisedPeer, const QString& currentPeer)
{
    return !advisedPeer.isEmpty() && !currentPeer.isEmpty() && advisedPeer != currentPeer;
}

QString refusalKind(const QString& error)
{
    const QString e = error.toLower();
    for (const char* k : {"membership", "rln", "delivery window", "notpropagated", "not propagated"})
        if (e.contains(QLatin1String(k))) return QStringLiteral("rln");
    for (const char* k : {"rate", "quota", "budget", "limit"})
        if (e.contains(QLatin1String(k))) return QStringLiteral("rate");
    for (const char* k : {"not started", "not connected", "no peer", "context not initialized", "disconnected"})
        if (e.contains(QLatin1String(k))) return QStringLiteral("notConnected");
    return QStringLiteral("other");
}

bool errorReachedNetwork(const QString& kind) { return kind == QLatin1String("NotStored"); }

// ---- RLN ----

QJsonObject stateObject(const QVariant& v)
{
    if (v.typeId() == QMetaType::QString || v.typeId() == QMetaType::QByteArray)
        return parseObject(v.toString());
    if (v.canConvert<QVariantMap>()) return QJsonObject::fromVariantMap(v.toMap());
    return {};
}

Scope scope(const QJsonObject& rlnState)
{
    return {str(rlnState, "registryId"), str(rlnState, "rlnIdentifier")};
}

QString statusBeforeQuery(const QJsonObject& rlnState, bool nodeCreated)
{
    if (!nodeCreated) return QString::fromLatin1(kUnknown);
    const QString state = str(rlnState, "state");
    if (state == QLatin1String("Disabled")) return QString::fromLatin1(kOff);
    if (state != QLatin1String("Ready")) return QString::fromLatin1(kUnknown);
    const Scope s = scope(rlnState);
    return s.registryId.isEmpty() || s.rlnIdentifier.isEmpty() ? QString::fromLatin1(kUnknown) : QString();
}

QString statusFromMembership(const QString& answer)
{
    bool ok = false;
    const QJsonObject o = parseObject(answer, &ok);
    if (!ok || o.value(QLatin1String("error")).isObject()) return QString::fromLatin1(kUnknown);  // in-band error
    const QString state = str(o, "state");
    if (state == QLatin1String(kActive)) return QString::fromLatin1(kActive);
    static const QStringList notActive{QStringLiteral("pending"), QStringLiteral("failed"), QStringLiteral("expired"),
                                       QStringLiteral("erased"), QStringLiteral("unknown")};
    return notActive.contains(state) ? QString::fromLatin1(kNotActive) : QString::fromLatin1(kUnknown);
}

// ---- the Desk's allocator ----

const Allocator& deskAllocator()
{
    // The Feedback Desk host runs membership_allocation_module with the "feedback-pow" verifier
    // (verify_auth below). Public route: the router forwards TCP 9101 to the Desk host.
    static const Allocator a{QStringLiteral("16Uiu2HAm8joneAQcg39oXopPvNpNPDdYdcWTu3YUdmqHKWBMa8xi"),
                             QStringLiteral("/dns4/sneg-logos.duckdns.org/tcp/9101"),
                             QStringLiteral("feedback-pow"),
                             QStringLiteral("feedback_core"),
                             20,  // the Desk's price; asking with fewer bits is refused there
                             QStringLiteral("100")};  // the Desk pays for at most this rate
    return a;
}

bool canAsk(const QString& answer)
{
    bool ok = false;
    const QJsonObject o = parseObject(answer, &ok);
    if (!ok || o.value(QLatin1String("error")).isObject()) return false;
    const QString state = str(o, "state");
    if (state == QLatin1String("failed") || state == QLatin1String("expired") || state == QLatin1String("erased"))
        return true;
    if (state != QLatin1String("unknown")) return false;
    const QJsonObject p = o.value(QLatin1String("provisioning")).toObject();
    static const QStringList busy{QStringLiteral("delegating"), QStringLiteral("waiting_for_wallet"),
                                  QStringLiteral("registering")};
    return !busy.contains(str(p, "step"));
}

QString registerOptions(const Allocator& a)
{
    const QJsonObject args{{QStringLiteral("bits"), a.bits}, {QStringLiteral("audience"), a.peerId}};
    const QList<QPair<QString, QString>> pairs{
        {QStringLiteral("delegated"), QStringLiteral("true")},
        {QStringLiteral("discover"), QStringLiteral("false")},
        {QStringLiteral("allocator_peer_id"), a.peerId},
        {QStringLiteral("allocator_multiaddr"), a.multiaddr},
        {QStringLiteral("rate_limit"), a.rateLimit},
        {QStringLiteral("auth_type"), a.authType},
        {QStringLiteral("auth_provider"), a.authProvider},
        {QStringLiteral("auth_args"), QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact))}};
    QJsonArray out;
    for (const auto& p : pairs) out.append(QJsonObject{{QStringLiteral("key"), p.first}, {QStringLiteral("value"), p.second}});
    return QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
}

Outcome outcome(const QString& answer)
{
    bool ok = false;
    const QJsonObject o = parseObject(answer, &ok);
    if (!ok) return {QStringLiteral("unknown"), {}};
    if (o.value(QLatin1String("error")).isObject()) {
        const QJsonObject e = o.value(QLatin1String("error")).toObject();
        const QString m = str(e, "message");
        return {QStringLiteral("failed"), m.isEmpty() ? str(e, "kind") : m};
    }
    const QString s = str(o, "state");
    if (s == QLatin1String("active") || s == QLatin1String("grace_period")) return {QStringLiteral("active"), {}};
    if (s == QLatin1String("pending")) return {QStringLiteral("pending"), {}};
    if (s == QLatin1String("failed")) {
        QString r = str(o, "failed_reason");
        static const QRegularExpression prefix(QStringLiteral("^allocation_failed:\\s*"));
        return {QStringLiteral("failed"), r.remove(prefix)};
    }
    return {QStringLiteral("unknown"), {}};
}

// ---- the form ----

QJsonObject checkForm(const QString& formJson, QString* error)
{
    auto fail = [error](const QString& code) {
        if (error) *error = code;
        return QJsonObject();
    };
    if (error) error->clear();
    QJsonParseError pe{};
    const QJsonDocument d = QJsonDocument::fromJson(formJson.toUtf8(), &pe);
    if (pe.error != QJsonParseError::NoError) return fail(QStringLiteral("not_json"));
    if (!d.isObject()) return fail(QStringLiteral("not_object"));
    const QJsonObject f = d.object();
    // Only what the form has: nothing identifying can ride along (no contact, no host details).
    for (auto it = f.begin(); it != f.end(); ++it)
        if (!formFields().contains(it.key())) return fail(QStringLiteral("unknown_field:") + it.key());
    const QString kind = str(f, "kind");
    if (kind != QLatin1String("quick") && kind != QLatin1String("questionnaire")) return fail(QStringLiteral("bad_kind"));

    const struct { const char* key; int max; } texts[] = {
        {"title", kTitleMax}, {"topic", 64}, {"message", kMessageMax}, {"build", kBuildMax}};
    for (const auto& t : texts) {
        const QJsonValue v = f.value(QLatin1String(t.key));
        if (v.isUndefined()) continue;
        if (!v.isString()) return fail(QStringLiteral("bad_type:") + QLatin1String(t.key));
        if (v.toString().size() > t.max) return fail(QStringLiteral("too_long:") + QLatin1String(t.key));
    }
    if (f.contains(QLatin1String("public_share")) && !f.value(QLatin1String("public_share")).isBool())
        return fail(QStringLiteral("bad_type:public_share"));
    if (f.contains(QLatin1String("topic")) && !topics().contains(str(f, "topic")))
        return fail(QStringLiteral("unknown_topic"));

    if (kind == QLatin1String("quick")) {
        if (f.contains(QLatin1String("answers"))) return fail(QStringLiteral("unknown_field:answers"));
        if (str(f, "title").trimmed().isEmpty() && str(f, "message").trimmed().isEmpty())
            return fail(QStringLiteral("empty"));
        return f;
    }
    // questionnaire: q1 is the 1-5 rating, the rest are text answers
    const QJsonValue av = f.value(QLatin1String("answers"));
    if (!av.isObject()) return fail(QStringLiteral("bad_type:answers"));
    const QJsonObject answers = av.toObject();
    if (answers.size() > kMaxAnswers) return fail(QStringLiteral("too_many_answers"));
    const QJsonValue rating = answers.value(QLatin1String("q1"));
    if (!rating.isDouble() || rating.toDouble() != rating.toInt() || rating.toInt() < 1 || rating.toInt() > 5)
        return fail(QStringLiteral("bad_rating"));
    for (auto it = answers.begin(); it != answers.end(); ++it) {
        if (it.key() == QLatin1String("q1")) continue;
        if (!it.value().isString()) return fail(QStringLiteral("bad_type:answers.") + it.key());
        if (it.value().toString().size() > kAnswerMax) return fail(QStringLiteral("too_long:answers.") + it.key());
    }
    return f;
}

QString topicFor(const QJsonObject& payload)
{
    return QString::fromLatin1(str(payload, "kind") == QLatin1String("questionnaire") ? kQuestionnaireTopic
                                                                                     : kQuickTopic);
}

QString referenceCode(quint32 r0, quint32 r1, quint32 r2, quint32 r3)
{
    QString s = QStringLiteral("FB-");
    for (const quint32 r : {r0, r1, r2, r3}) s += QLatin1Char(kRefAlphabet[r % 32]);
    return s;
}

QString deskAskRefusal(const Caller& c)
{
    const bool named = c.kind == QLatin1String("module") || c.kind == QLatin1String("operator");
    const bool known = c.kind == QLatin1String("host") || c.kind == QLatin1String("derived") || named;
    // Unknown, empty, an arm this build doesn't know, or a named arm with no name: nobody to check.
    if (!known || (named && c.name.isEmpty())) return QStringLiteral("caller_unknown");
    if (c.kind == QLatin1String("module") && c.name == QLatin1String(kDeskAskCaller)) return {};
    return QStringLiteral("caller_not_allowed");
}

QString describe(const Caller& c)
{
    if (c.kind.isEmpty()) return QStringLiteral("unknown");
    return c.name.isEmpty() ? c.kind : c.kind + QLatin1Char(':') + c.name;
}

}  // namespace fblogic
