// askwin —— ask-gateway 的窗口宿主（M3：QWebChannel 桥 + 树状向导）
//
// 读一份 ask 请求 JSON，弹一个 Qt WebEngine 窗口；页面通过 QWebChannel 把答案
// 回传给 C++（title 回传保留为降级路径），写盘后退出。
//
// 用法：
//   askwin ask.json answer.json [--timeout 90] [--selftest] [--shot out.png]
//   --selftest 下窗口不可见（offscreen），加载完成后自动点第一个选项，用于 CI。
#include <QApplication>
#include <QCloseEvent>
#include <QDebug>
#include <QEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QJsonValue>
#include <QLabel>
#include <QMouseEvent>
#include <QScreen>
#include <QToolButton>
#include <QVBoxLayout>
#include "config.h"
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QWebChannel>
#include <QWebEnginePage>
#include <QWebEngineView>
#include <QWindow>

QString g_answerPath;
static bool g_integrated = false;
static QString g_theme = "graphite";
static QElapsedTimer g_clock;

static QString esc(const QString &s) {
    QString o = s;
    o.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;");
    return o;
}

// ---------- 树状向导 -> 一段内联 JSON，交给页面 JS 渲染 ----------
static QJsonObject wizardJson(const QJsonObject &blk) {
    return QJsonObject{
        {"root", blk.value("root")},
        {"nodes", blk.value("nodes")},
    };
}


static QString renderTable(const QJsonObject &blk) {
    QString h = "<table class='tbl'>";
    const QJsonArray cols = blk.value("columns").toArray();
    if (!cols.isEmpty()) {
        h += "<tr>";
        for (const auto &c : cols) h += "<th>" + esc(c.toString()) + "</th>";
        h += "</tr>";
    }
    for (const auto &r : blk.value("rows").toArray()) {
        h += "<tr>";
        for (const auto &c : r.toArray()) h += "<td>" + esc(c.toString()) + "</td>";
        h += "</tr>";
    }
    h += "</table>";
    if (blk.value("caption").toString().size())
        h += "<p class='cap'>" + esc(blk.value("caption").toString()) + "</p>";
    return h;
}

static QString renderDiff(const QJsonObject &blk) {
    QString text = blk.value("text").toString();
    if (text.isEmpty()) return "";
    QString h = "<pre class='diff'>";
    for (const QString &ln : text.split('\n')) {
        QString cls = "ctx";
        if (ln.startsWith("+++") || ln.startsWith("---") || ln.startsWith("@@") || ln.startsWith("diff ")) cls = "hd";
        else if (ln.startsWith("+")) cls = "add";
        else if (ln.startsWith("-")) cls = "del";
        h += "<span class='" + cls + "'>" + esc(ln) + "\n</span>";
    }
    return h + "</pre>";
}

static QString renderMulti(const QJsonObject &blk) {
    QString h = "<div class='multi'>";
    if (blk.value("title").toString().size())
        h += "<div class='mt'>" + esc(blk.value("title").toString()) + "</div>";
    for (const auto &i : blk.value("items").toArray()) {
        const QJsonObject o = i.toObject();
        h += "<label><input type='checkbox' data-pick='" + esc(o.value("id").toString()) + "'>"
             "<span><b>" + esc(o.value("label").toString()) + "</b>"
             + (o.value("note").toString().size()
                    ? "<div class='note'>" + esc(o.value("note").toString()) + "</div>" : "")
             + "</span></label>";
    }
    return h + "</div>";
}

static QString renderEvidence(const QJsonObject &blk) {
    const QJsonArray items = blk.value("items").toArray();
    if (items.isEmpty()) return "";
    QString h = "<details class='ev'><summary>依据 · " + QString::number(items.size()) + " 条（点开）</summary>";
    for (const auto &i : items) {
        const QJsonObject o = i.toObject();
        h += "<div class='e'><span class='lbl'>" + esc(o.value("label").toString()) + "</span>"
             + esc(o.value("text").toString()) + "</div>";
    }
    return h + "</details>";
}


// ---------- 主题 ----------
static QString themeVars(const QString &t) {
    if (t == "aurora")
        return "--bg:#0a1020;--card:rgba(23,32,54,.72);--code:rgba(12,18,34,.86);--btn:rgba(30,42,70,.85);"
               "--on:rgba(44,66,116,.72);--line:rgba(122,162,255,.22);--fg:#e8eeff;--muted:#9aa8c8;"
               "--acc:#7aa2ff;--acc2:#5ee0b0;--accfg:#08101f";
    if (t == "cyber")
        return "--bg:#06060a;--card:#0e0f18;--code:#080910;--btn:#151726;--on:#1b1630;"
               "--line:#2a2440;--fg:#ece9ff;--muted:#8b86a8;--acc:#00e5ff;--acc2:#ff3ea5;--accfg:#041014";
    if (t == "paper")
        return "--bg:#f6f3ec;--card:#fffdf8;--code:#f2eee3;--btn:#ece7db;--on:#e6dfd0;"
               "--line:#ddd6c8;--fg:#221f1a;--muted:#6f6a5f;--acc:#8a5a2b;--acc2:#2f6b4f;--accfg:#ffffff";
    return "--bg:#0e1014;--card:#171a21;--code:#0f1218;--btn:#1a1f27;--on:#1a2333;"
           "--line:#2b313c;--fg:#e7eaf0;--muted:#98a0ad;--acc:#5b8cff;--acc2:#2bb673;--accfg:#0b1020";
}

static QString themeExtra(const QString &t) {
    if (t == "aurora")
        return "body{background:radial-gradient(1100px 560px at 6% -18%,rgba(96,140,255,.52),transparent 58%),"
               "radial-gradient(900px 520px at 102% 8%,rgba(94,224,176,.26),transparent 56%),"
               "radial-gradient(800px 420px at 50% 122%,rgba(160,110,255,.22),transparent 60%),#070c1a}"
               ".card,details.ev,.multi{backdrop-filter:blur(12px)}"
               ".card{box-shadow:0 0 0 1px rgba(255,255,255,.04) inset,0 8px 30px rgba(4,10,30,.4)}"
               "button.primary{box-shadow:0 6px 22px rgba(122,162,255,.45)}";
    if (t == "cyber")
        return "body{background-image:radial-gradient(800px 300px at 50% -10%,rgba(255,62,165,.14),transparent 70%),"
               "linear-gradient(rgba(0,229,255,.075) 1px,transparent 1px),"
               "linear-gradient(90deg,rgba(0,229,255,.075) 1px,transparent 1px);"
               "background-size:100% 100%,26px 26px,26px 26px}"
               "h1{letter-spacing:.02em;text-shadow:0 0 18px rgba(0,229,255,.35)}"
               ".card{border-color:rgba(0,229,255,.18)}"
               ".card.on{box-shadow:0 0 0 1px rgba(0,229,255,.6),0 0 26px rgba(0,229,255,.18)}"
               "button.primary{box-shadow:0 0 20px rgba(0,229,255,.45)}";
    if (t == "paper")
        return "body{background:linear-gradient(180deg,#faf7f0,#f3efe6)}"
               ".card,details.ev,.multi{box-shadow:0 2px 10px rgba(60,50,30,.06)}"
               "h1{font-family:\"Noto Serif CJK SC\",Georgia,serif}"
               "button.primary{background:var(--acc);color:#fff}";
    return "";
}

// 渲染：headline / detail / choice_cards / wizard / table / diff / multi / evidence
static QString buildHtml(const QJsonObject &ask) {
    const QString theme = ask.value("theme").toString().isEmpty() ? g_theme : ask.value("theme").toString();
    const QString headline = ask.value("headline").toString();
    const QString detail = ask.value("detail").toString();
    QString content;
    QJsonArray wizards;
    const QJsonArray items = ask.value("blocks").toArray();
    for (const auto &b : items) {
        const QJsonObject blk = b.toObject();
        const QString type = blk.value("type").toString();
        if (type == "choice_cards") {
            content += "<div class='cards'>";
            for (const auto &it : blk.value("items").toArray()) {
                const QJsonObject o = it.toObject();
                QString cons = o.value("consequence").toString();
                content += QString(
                    "<div class='card' data-choice='%1' onclick=\"pick(this,'%1')\">"
                    "<div class='t'>%2%3</div><div class='why'>%4</div></div>")
                    .arg(esc(o.value("id").toString()), esc(o.value("label").toString()),
                         o.value("recommended").toBool() ? "<span class='badge'>推荐</span>" : "",
                         esc(cons));
            }
            content += "</div>";
        } else if (type == "wizard") {
            content += "<div id='wizardBox'></div>";
            wizards.append(wizardJson(blk));
        } else if (type == "table") {
            content += renderTable(blk);
        } else if (type == "diff") {
            content += renderDiff(blk);
        } else if (type == "multi_list") {
            content += renderMulti(blk);
        } else if (type == "evidence") {
            content += renderEvidence(blk);
        }
    }
    const QString wizardData =
        QJsonDocument(wizards).toJson(QJsonDocument::Compact);

    return QString(R"HTML(
<!DOCTYPE html><html lang="zh-CN"><head><meta charset="utf-8"><style>
:root{__THEMEVARS__}
*{box-sizing:border-box}
body{margin:0;padding:18px 18px 72px;background:var(--bg);color:var(--fg);
 font:13.5px/1.6 "Noto Sans CJK SC",system-ui,sans-serif}
h1{font-size:16px;margin:0 0 4px;position:relative;padding-left:11px}h1:before{content:"";position:absolute;left:0;top:2px;bottom:2px;width:3px;border-radius:2px;background:linear-gradient(180deg,var(--acc),var(--acc2))}
p.sub{color:var(--muted);font-size:12.5px;margin:0 0 14px}
.cards{display:grid;grid-template-columns:repeat(2,1fr);gap:10px}
.card{border:1px solid var(--line);border-radius:12px;padding:12px;background:var(--card);cursor:pointer}
.card.on{border-color:var(--acc);background:var(--on)}
.t{font-weight:600;font-size:13.5px}
.badge{font-size:10.5px;background:var(--acc2);color:#0d1a12;padding:1px 6px;border-radius:999px;margin-left:6px}
.why{font-size:11.5px;color:var(--muted);margin-top:6px}
table.tbl{width:100%;border-collapse:collapse;margin-top:12px;font-size:12.5px}
table.tbl th,table.tbl td{border:1px solid var(--line);padding:6px 8px;text-align:left}
table.tbl th{background:var(--btn);color:var(--muted);font-weight:600}
p.cap{color:var(--muted);font-size:11px;margin:6px 0 0}
pre.diff{margin-top:12px;background:var(--code);border:1px solid var(--line);border-radius:10px;padding:10px;
 font:12px/1.55 "JetBrains Mono",monospace;overflow:auto;max-height:180px;white-space:pre-wrap}
pre.diff .add{color:#7ee2a8}pre.diff .del{color:#ff9a9a}pre.diff .ctx{color:#98a0ad}pre.diff .hd{color:#8fb4ff}
details.ev{margin-top:12px;border:1px solid var(--line);border-radius:10px;background:var(--code);padding:8px 10px}
details.ev summary{cursor:pointer;color:var(--muted);font-size:12px}
details.ev .e{margin:8px 0 0;font-size:12px}details.ev .lbl{color:var(--acc);margin-right:6px}
.multi{margin-top:12px;border:1px solid var(--line);border-radius:12px;background:var(--card);padding:10px}
.multi .mt{font-weight:600;font-size:13px;margin-bottom:4px}
.multi label{display:flex;gap:8px;align-items:flex-start;padding:6px 2px;font-size:12.5px}
.multi .note{color:var(--muted);font-size:11.5px}
#holdbar{position:fixed;left:0;right:0;bottom:0;height:4px;background:transparent;display:none}
#holdbar.on{display:block}
#holdbar i{display:block;height:100%;width:0%;background:var(--acc2);transition:width .05s linear}
textarea{width:100%;margin-top:12px;background:var(--code);border:1px solid var(--line);border-radius:10px;
 color:var(--fg);padding:10px;font:12.5px/1.6 inherit;min-height:60px}
.foot{position:fixed;left:0;right:0;bottom:0;padding:10px 18px;background:var(--bg);border-top:1px solid var(--line);display:flex;justify-content:space-between;gap:8px;align-items:center}
.left{display:flex;gap:8px}
.right{display:flex;gap:8px}
button{border:1px solid var(--line);background:var(--btn);color:var(--muted);border-radius:10px;padding:8px 15px}
button.primary{background:var(--acc);border-color:var(--acc);color:var(--accfg);font-weight:600}
button.ghost{background:transparent}
.crumb{font-size:11.5px;color:var(--muted);margin:0 0 10px}
.wz{padding:10px;border:1px solid var(--line);border-radius:12px;background:#12161d}
.wz .q{font-weight:600;margin:2px 0 8px}
.wz .cards{grid-template-columns:repeat(2,1fr)}
.wz .card{padding:10px}
.leaf{color:var(--muted);font-size:12px;margin-top:8px}
__THEMEPOLISH__
__THEMEEXTRA__
</style></head><body data-level="__LEVEL__">
<h1__H1ATTR__>__HEADLINE__ __LEVELBADGE__</h1><p class="sub">__DETAIL__</p>
<div id="content">__BLOCKS__</div>
<textarea id="remark" placeholder="补充意见（可空）"></textarea>
<div class="foot">
  <div class="left">
    <button class="ghost" onclick="submit('cancel')">取消</button>
    <button id="unsureBtn" class="ghost">我不确定，你去查</button>
  </div>
  <div class="right">
    <button id="wzBack" class="ghost" style="display:none" onclick="wzBack()">上一步</button>
    <div id="holdbar"><i></i></div>
    <button id="submitBtn" class="primary">提交</button>
  </div>
</div>
<script>
var chosen = null;
function pick(el, id){ document.querySelectorAll('.card').forEach(function(c){c.classList.remove('on')});
  el.classList.add('on'); chosen = id; }
var LVL = document.body.dataset.level || 'L1';
var submitBtn = document.getElementById('submitBtn');
var holdTimer = null, holdStart = 0, HOLD_MS = 1200;
function holdBegin(e){
  if (LVL !== 'L3') return;
  e.preventDefault();
  holdStart = Date.now();
  document.getElementById('holdbar').classList.add('on');
  holdTimer = setInterval(function(){
    var p = Math.min(1, (Date.now()-holdStart)/HOLD_MS);
    document.querySelector('#holdbar i').style.width = (p*100)+'%';
    if (p >= 1) { holdEnd(false); submit('click'); }
  }, 30);
}
function holdEnd(cancel){
  if (holdTimer) { clearInterval(holdTimer); holdTimer = null; }
  var bar = document.getElementById('holdbar');
  if (!bar) return;
  bar.classList.remove('on');
  if (cancel !== true) document.querySelector('#holdbar i').style.width = '0%';
}
if (LVL === 'L3') {
  submitBtn.textContent = '按住 1.2 秒确认';
  submitBtn.addEventListener('mousedown', holdBegin);
  submitBtn.addEventListener('touchstart', holdBegin, {passive:false});
  ['mouseup','mouseleave','touchend','touchcancel'].forEach(function(ev){
    submitBtn.addEventListener(ev, function(){ holdEnd(false); });
  });
} else {
  submitBtn.addEventListener('click', function(){ submit('click'); });
}
var unsureBtn = document.getElementById('unsureBtn');
if (unsureBtn) unsureBtn.addEventListener('click', function(){ submit('unsure', true); });

function submit(via, unsure){
  if (window.__sent) return; window.__sent = true;
  var picks = Array.prototype.slice.call(document.querySelectorAll('.multi input:checked'))
                 .map(function(x){ return x.dataset.pick; });
  var d = {choice: chosen||'', custom: document.getElementById('remark').value,
           picks: picks, unsure: !!unsure,
           via: via, path: (window.wzPath||[]), leaf: (window.wzLeaf||'')};
  if (window.gateway && window.gateway.submit) { gateway.submit(JSON.stringify(d)); }
  else { document.title = 'ASK:' + encodeURIComponent(JSON.stringify(d)); }
}

// ---- 树状向导：nodes = {id:{q, options:[{id,label,consequence,next}]}} ----
var WZ = __WIZARDS__;      // 数组；本期只渲染第一个
var wzPath = [], wzLeaf = '', wzNode = '';
window.wzPath = wzPath;
function renderWz(){
  var box = document.getElementById('wizardBox');
  if (!WZ.length) return;
  var w = WZ[0], node = WZ.length && wzNode ? wzNode : (w.root||'');
  if (!node) {
    // 没有显式 root：取 steps 里第一个
    node = (w.steps && w.steps[0] && w.steps[0].id) || '';
  }
  var n = (w.nodes||{})[node];
  if (!n) { box.innerHTML = ''; return; }
  wzNode = node;
  var crumb = wzPath.length ? ('第 ' + (wzPath.length+1) + ' 步 · ' + wzPath.join(' → ')) : '第 1 步';
  var html = '<div class="wz"><div class="crumb">'+crumb+'</div><div class="q"></div><div class="cards">';
  (n.options||[]).forEach(function(o){
    html += '<div class="card" data-wz="'+o.id+'" onclick="wzPick(\''+o.id+'\',\''+(o.next||'')+'\')">'
         +  '<div class="t"></div><div class="why"></div></div>';
  });
  html += '</div></div>';
  box.innerHTML = html;
  box.querySelector('.q').textContent = n.q || '';
  var cards = box.querySelectorAll('[data-wz]');
  (n.options||[]).forEach(function(o,i){
    cards[i].querySelector('.t').textContent = o.label || o.id;
    cards[i].querySelector('.why').textContent = o.consequence || '';
  });
  document.getElementById('wzBack').style.display = wzPath.length ? 'inline-block' : 'none';
}
function wzPick(id, next){
  wzPath.push(id);
  if (next && WZ[0].nodes && WZ[0].nodes[next]) { wzNode = next; renderWz(); return; }
  // 叶子
  wzLeaf = id;
  var box = document.getElementById('wizardBox');
  box.innerHTML = '<div class="wz"><div class="crumb">已完成</div><div class="q"></div>'
                + '<div class="leaf"></div></div>';
  box.querySelector('.q').textContent = '选择：' + wzPath.join(' → ');
  var leaf = (WZ[0].nodes||{})[wzNode] && (WZ[0].nodes[wzNode].options||[]).find(function(o){return o.id===id;});
  box.querySelector('.leaf').textContent = (leaf && leaf.consequence) ? leaf.consequence : '';
  document.getElementById('wzBack').style.display = 'inline-block';
}
function wzBack(){
  if (!wzPath.length) return;
  wzPath.pop(); wzLeaf = '';
  // 简单回退：从 root 重放剩余路径
  wzNode = (WZ[0].root || (WZ[0].steps && WZ[0].steps[0] && WZ[0].steps[0].id) || '');
  for (var i=0;i<wzPath.length;i++){
    var n = WZ[0].nodes[wzNode];
    var opt = n && (n.options||[]).find(function(o){return o.id===wzPath[i];});
    wzNode = opt && opt.next ? opt.next : '';
  }
  renderWz();
}
renderWz();
setTimeout(function(){window.scrollTo(0,0);},0);
</script></body></html>
)HTML")
        .replace("__HEADLINE__", esc(headline))
        .replace("__DETAIL__", esc(detail))
        .replace("__BLOCKS__", content)
        .replace("__THEMEVARS__", themeVars(theme))
        .replace(
        "__THEMEPOLISH__",
        ".card{transition:transform .12s ease,box-shadow .12s ease}"
        ".card:hover{transform:translateY(-1px);box-shadow:0 8px 24px rgba(0,0,0,.22)}"
        "button{transition:border-color .12s ease,color .12s ease,transform .08s ease}"
        "button:hover{border-color:var(--acc);color:var(--fg)}"
        "button:active{transform:translateY(1px)}"
        "::-webkit-scrollbar{width:10px;height:10px}"
        "::-webkit-scrollbar-thumb{background:var(--line);border-radius:6px}")
        .replace("__THEMEEXTRA__", themeExtra(theme))
        .replace("__LEVEL__", esc(ask.value("level").toString("L1")))
        .replace("__H1ATTR__", g_integrated ? QString(" style=\"display:none\"") : QString())
        .replace("__LEVELBADGE__", ask.value("level").toString() == "L3" ? "<span class='badge' style='background:#f0a020'>强制确认</span>" : "")
        .replace("__WIZARDS__", wizardData);
}

#include "bridge.h"
#include "bridge.moc"

class AskPage : public QWebEnginePage {
public:
    using QWebEnginePage::QWebEnginePage;
    // 降级路径：桥不可用时仍用 title 回传
    void onTitle(const QString &t) {
        if (!t.startsWith("ASK:")) return;
        QJsonObject d = QJsonDocument::fromJson(QUrl::fromPercentEncoding(t.mid(4).toUtf8()).toUtf8()).object();
        d["ts"] = QString::number(QDateTime::currentSecsSinceEpoch());
        d["bridge"] = "title-fallback";
        QFile f(g_answerPath);
        f.open(QIODevice::WriteOnly);
        f.write(QJsonDocument(d).toJson(QJsonDocument::Indented));
        f.close();
        qInfo().noquote() << "ANSWER(fallback) " << QJsonDocument(d).toJson(QJsonDocument::Compact);
        QApplication::quit();
    }
};

// ---------- 窗口外观：条 + 配色 ----------
struct Pal { QString bg, line, fg, acc; };
static Pal barPal(const QString &t) {
    if (t == "aurora") return {"#101a33", "rgba(122,162,255,.28)", "#e8eeff", "#7aa2ff"};
    if (t == "cyber")  return {"#0d0e16", "#2a2440", "#ece9ff", "#00e5ff"};
    if (t == "paper")  return {"#efe9dc", "#ddd6c8", "#221f1a", "#8a5a2b"};
    return {"#14171e", "#2b313c", "#e7eaf0", "#5b8cff"};
}

class TitleBar : public QWidget {
public:
    explicit TitleBar(const QString &title, const Pal &p, bool l3 = false, QWidget *parent = nullptr)
        : QWidget(parent), m_full(title) {
        setFixedHeight(36);
        setStyleSheet(QString("QWidget#bar{background:%1;border-bottom:1px solid %2}"
                              "QLabel#ttl{color:%3;font-size:13px;font-weight:600}"
                              "QToolButton{color:%3;border:0;background:transparent;font-size:14px}"
                              "QToolButton:hover{color:%4}")
                          .arg(p.bg, p.line, p.fg, p.acc));
        setObjectName("bar");
        auto *lay = new QHBoxLayout(this);
        lay->setContentsMargins(12, 0, 6, 0);
        lay->setSpacing(6);
        auto *t = new QLabel(this);
        t->setObjectName("ttl");
        t->setText(title);
        lay->addWidget(t, 1);
        if (l3) {
            auto *b = new QLabel(QString::fromUtf8("强制确认"), this);
            b->setStyleSheet("background:#f0a020;color:#1a1405;border-radius:4px;"
                             "padding:2px 8px;font-size:11px;font-weight:600");
            lay->addWidget(b, 0);
        }
        auto *close = new QToolButton(this);
        close->setText(QString::fromUtf8("\u2715"));
        close->setFixedSize(26, 26);
        close->setCursor(Qt::PointingHandCursor);
        QObject::connect(close, &QToolButton::clicked, [this] {
            if (auto *w = window()) w->close();
        });
        lay->addWidget(close, 0);
    }
protected:
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton) {
            if (auto *h = window()->windowHandle()) h->startSystemMove();
        }
    }
    void resizeEvent(QResizeEvent *) override {
        auto *lbl = findChild<QLabel *>("ttl");
        if (lbl) lbl->setText(lbl->fontMetrics().elidedText(m_full, Qt::ElideRight, width() - 70));
    }
private:
    QString m_full;
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QElapsedTimer boot; boot.start();

    QStringList args = app.arguments();
    if (args.contains("--mock")) {
        const QString mp = args.value(args.indexOf("--mock") + 1);
        QWidget *mw = new QWidget;
        mw->setWindowTitle("chatwin-mock");
        mw->resize(900, 660);
        QWebEngineView *mv = new QWebEngineView(mw);
        mv->setGeometry(0, 0, 900, 660);
        mv->setUrl(QUrl::fromLocalFile(mp));
        mw->show();
        return app.exec();
    }
    if (args.size() < 3) { qCritical() << "用法: askwin ask.json answer.json [--timeout 90] [--selftest] [--shot out.png]"; return 2; }
    const QString askPath = args.at(1);
    g_answerPath = args.at(2);
    const bool selftest = args.contains("--selftest");
    QString shot;
    for (int i = 2; i + 1 < args.size(); ++i) if (args[i] == "--shot") shot = args[i+1];
    int timeout = 90, shotDelay = 1000;
    for (int i = 2; i + 1 < args.size(); ++i) {
        if (args[i] == "--timeout") timeout = args[i+1].toInt();
        if (args[i] == "--shot-delay") shotDelay = args[i+1].toInt();
    }

    QFile f(askPath);
    if (!f.open(QIODevice::ReadOnly)) { qCritical() << "打不开请求文件"; return 2; }
    const QJsonObject ask = QJsonDocument::fromJson(f.readAll()).object();

    const QString theme = ask.value("theme").toString().isEmpty()
        ? cfgGet("theme", "graphite").toString() : ask.value("theme").toString();
    const QString decor = ask.value("decor").toString().isEmpty()
        ? cfgGet("decor", "integrated").toString() : ask.value("decor").toString();
    const bool integrated = decor != "native";
    g_integrated = integrated;
    g_theme = theme;

    QFile jsf(QCoreApplication::applicationDirPath() + "/qwebchannel.js");
    const QString channelJs = jsf.open(QIODevice::ReadOnly) ? QString::fromUtf8(jsf.readAll()) : QString();
    if (channelJs.isEmpty()) qWarning() << "缺 qwebchannel.js，将走 title 降级";

    QWidget win;
    win.setObjectName("root");
    win.setAttribute(Qt::WA_DeleteOnClose, false);
    auto *lay = new QVBoxLayout(&win);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);

    QWebEngineView view;
    AskPage *page = new AskPage(&view);
    view.setPage(page);
    QObject::connect(page, &QWebEnginePage::titleChanged, page, &AskPage::onTitle);

    Bridge bridge;
    QWebChannel channel(&view);
    channel.registerObject("gateway", &bridge);
    page->setWebChannel(&channel);

    const QString headline = ask.value("headline").toString();
    const QString level = ask.value("level").toString("L1");
    if (integrated) {
        win.setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
        lay->addWidget(new TitleBar(headline, barPal(theme), level == "L3", &win), 0);
    }
    lay->addWidget(&view, 1);
    win.setWindowTitle(headline);

    if (!selftest && (level == "L2" || level == "L3")) win.setWindowFlag(Qt::WindowStaysOnTopHint, true);
    if (selftest) { win.setAttribute(Qt::WA_DontShowOnScreen, true); view.setAttribute(Qt::WA_DontShowOnScreen, true); }
    qInfo() << "QApplication ready:" << boot.elapsed() << "ms";

    QObject::connect(&view, &QWebEngineView::loadFinished, [&, shot](bool ok) {
        qInfo() << "page loaded:" << boot.elapsed() << "ms ok=" << ok;

        if (!channelJs.isEmpty()) {
            page->runJavaScript(channelJs);
            page->runJavaScript(
                "new QWebChannel(qt.webChannelTransport, function(ch){"
                "  window.gateway = ch.objects.gateway; window.__ready = true;"
                "  window.scrollTo(0,0);"
                "});");
        }

        if (qgetenv("ASK_DEBUG_JS") == "1") {
            QTimer::singleShot(900, [page] {
                page->runJavaScript("JSON.stringify({y:scrollY,h:document.body.scrollHeight,t:document.body.innerText.slice(0,60),w:innerWidth,hh:innerHeight})",
                    [](const QVariant &v){ qInfo().noquote() << "JS " << v.toString(); });
            });
        }
        if (!shot.isEmpty()) {
            QTimer::singleShot(qEnvironmentVariableIntValue("ASK_SHOT_DELAY_MS") ? qEnvironmentVariableIntValue("ASK_SHOT_DELAY_MS") : shotDelay, [&view, &win, shot] {
                (win.isVisible() ? win.grab() : view.grab()).save(shot);
                qInfo() << "screenshot saved:" << shot;
                if (qgetenv("ASK_SHOT_ONLY") == "1") QApplication::quit();
            });
        }

        if (selftest) {
            auto *poll = new QTimer(&view);
            poll->setInterval(150);
            QObject::connect(poll, &QTimer::timeout, [&, poll] {
                page->runJavaScript("window.__ready===true || window.gateway!==undefined",
                    [&, poll](const QVariant &v) {
                        if (!v.toBool()) return;
                        page->runJavaScript(R"JS(
                          (function step(n){
                            var wz = document.querySelector('[data-wz]');
                            if (wz && n > 0) { wz.click(); setTimeout(function(){ step(n-1); }, 250); return; }
                            var c = document.querySelector('[data-choice]');
                            if (c) { pick(c, c.dataset.choice); submit('click'); return; }
                            var m = document.querySelector('.multi input');
                            if (m) { m.checked = true; submit('click'); return; }
                            var ub = document.getElementById('unsureBtn');
                            if (ub) { ub.click(); return; }
                            submit('click');
                          })(3); 'x';
                        )JS",
                            [](const QVariant &) { qInfo() << "selftest clicked"; });
                        poll->stop();
                    });
            });
            poll->start();
            QTimer::singleShot(5000, [] { qInfo() << "selftest timeout"; QApplication::quit(); });
        }
    });

    // 位置：记住上次，但校验它仍落在某块屏幕里；否则居中
    bool applying = false;
    const QJsonObject pos = cfgGet("position").toObject();
    win.resize(760, 600);
    if (!selftest && cfgGet("remember_position", true).toBool() && pos.contains("x") && pos.contains("y")) {
        const QRect want(pos.value("x").toInt(), pos.value("y").toInt(), 760, 600);
        bool ok = false;
        for (const QScreen *sc : QGuiApplication::screens()) {
            const QRect g = sc->availableGeometry();
            const QRect inter = g.intersected(want);
            if (inter.width() * inter.height() >= 0.3 * want.width() * want.height()) { ok = true; break; }
        }
        if (ok) { applying = true; win.move(want.topLeft()); win.resize(want.size()); }
    }
    if (!pos.contains("x") || applying == false) {
        if (const QScreen *sc = QGuiApplication::primaryScreen()) {
            const QRect g = sc->availableGeometry();
            win.move(g.center() - QPoint(380, 300));
        }
    }
    applying = false;

    QTimer posTimer;
    posTimer.setSingleShot(true);
    posTimer.setInterval(600);
    QObject::connect(&posTimer, &QTimer::timeout, [&win, selftest] {
        if (selftest) return;
        cfgSet("position", QJsonObject{{"x", win.x()}, {"y", win.y()}});
    });
    struct MoveWatch : QObject {
        QTimer *t = nullptr;
        bool eventFilter(QObject *, QEvent *e) override {
            if (e->type() == QEvent::Move || e->type() == QEvent::Resize) t->start();
            return false;
        }
    };
    static MoveWatch mw;
    mw.t = &posTimer;
    win.installEventFilter(&mw);

    const QString html = buildHtml(ask);
    if (!qEnvironmentVariable("ASK_DUMP_HTML").isEmpty()) {
        QFile df(qEnvironmentVariable("ASK_DUMP_HTML")); df.open(QIODevice::WriteOnly);
        df.write(html.toUtf8()); df.close();
    }
    view.setHtml(html, QUrl("asklive://local/"));

    if (!selftest) {
        win.show();
        if (level == "L2" || level == "L3") { win.raise(); win.activateWindow(); }
    }
    QTimer::singleShot(timeout * 1000, [] { qInfo() << "timeout"; QApplication::quit(); });
    const int rc = app.exec();
    qInfo() << "exit after:" << boot.elapsed() << "ms";
    if (!QFile::exists(g_answerPath)) return 3;
    return rc;
}
