//-----------------------------------------------------------------------------
// Control of the running program by an AI client, over a local socket. The
// other end is the MCP server in python/solvespace_mcp.py.
//
// Rather than a separate interface to every feature, a request works the same
// controls that the user has: it selects things, chooses menu commands, and
// follows links in the text window. Only drawing is different, since that
// would otherwise need a mouse.
//
// Everything runs in the main thread, from its event loop. Each connection carries
// one request, a line of tab-separated fields: the action, then key=value
// pairs, with backslash, tab and newline escaped. The reply is a JSON object.
//-----------------------------------------------------------------------------
#include "solvespace.h"
#include "config.h"

#if defined(HAVE_MCP)

#include "mcp.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <list>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace SolveSpace {
namespace Mcp {

using Platform::MessageDialog;

//-----------------------------------------------------------------------------
// Writing JSON
//-----------------------------------------------------------------------------

static std::string Quote(const std::string &s) {
    std::string r = "\"";
    for(char c : s) {
        if(c == '"' || c == '\\') {
            r += '\\';
            r += c;
        } else if((unsigned char)c < 0x20) {
            r += ssprintf("\\u%04x", c);
        } else {
            r += c;
        }
    }
    return r + "\"";
}

static std::string Bool(bool b) { return b ? "true" : "false"; }

static std::string Number(double v) {
    // JSON has no way to write these. (Despite its name, this is true for the
    // numbers that are not reasonable.)
    if(IsReasonable(v)) return "null";
    // Don't bother with rounding errors, or with writing -0.
    return ssprintf("%.8g", fabs(v) < 1e-9 ? 0 : v);
}

static std::string Coordinates(Vector v) {
    return "[" + Number(v.x) + "," + Number(v.y) + "," + Number(v.z) + "]";
}

class Object {
    std::string text;

public:
    Object &Add(const std::string &key, const std::string &json) {
        text += (text.empty() ? "" : ",") + Quote(key) + ":" + json;
        return *this;
    }
    std::string Json() const { return "{" + text + "}"; }
    size_t Size() const { return text.size(); }
};

static std::string Array(const std::vector<std::string> &items) {
    std::string r;
    for(const std::string &item : items) {
        r += (r.empty() ? "" : ",") + item;
    }
    return "[" + r + "]";
}

static std::string Strings(std::vector<std::string> items) {
    for(std::string &item : items) item = Quote(item);
    return Array(items);
}

//-----------------------------------------------------------------------------
// The request being handled
//-----------------------------------------------------------------------------

struct Call {
    std::string                         action;
    std::map<std::string, std::string>  args;

    // What went wrong, and what the user would have seen in dialog boxes
    std::vector<std::string>            errors;
    std::vector<std::string>            messages;
    bool                                usedPath = false;

    std::string Get(const std::string &key) const {
        auto it = args.find(key);
        return (it == args.end()) ? "" : it->second;
    }
    bool Has(const std::string &key) const { return args.count(key) != 0; }
};

// Set only while a request is being handled
static Call *current;

bool HandlingRequest() { return current != NULL; }

static bool Fail(const std::string &error) {
    current->errors.push_back(error);
    return false;
}

static std::string Unescape(const std::string &s) {
    std::string r;
    for(size_t i = 0; i < s.size(); i++) {
        if(s[i] == '\\' && i + 1 < s.size()) {
            i++;
            r += (s[i] == 'n') ? '\n' : (s[i] == 't') ? '\t' : s[i];
        } else {
            r += s[i];
        }
    }
    return r;
}

static std::vector<std::string> Split(const std::string &s, char separator) {
    std::vector<std::string> r;
    if(s.empty()) return r;
    size_t start = 0;
    for(;;) {
        size_t end = s.find(separator, start);
        r.push_back(s.substr(start, end - start));
        if(end == std::string::npos) return r;
        start = end + 1;
    }
}

static bool ParseNumber(const std::string &s, double *v) {
    char *end;
    *v = strtod(s.c_str(), &end);
    return !s.empty() && *end == '\0' && !IsReasonable(*v);
}

//-----------------------------------------------------------------------------
// Stand-ins for dialog boxes
//-----------------------------------------------------------------------------

static std::vector<std::weak_ptr<void>> userDialogs;

void NoteUserDialog(const std::shared_ptr<void> &dialog) {
    userDialogs.push_back(dialog);
}

static bool UserDialogOpen() {
    userDialogs.erase(std::remove_if(userDialogs.begin(), userDialogs.end(),
                                     [](const std::weak_ptr<void> &d) { return d.expired(); }),
                      userDialogs.end());
    return !userDialogs.empty();
}

class MessageDialogStandIn final : public MessageDialog {
    Type                    type = Type::INFORMATION;
    std::string             message, description;
    std::vector<Response>   offered;

    static std::string Name(Response r) {
        switch(r) {
            case Response::YES:    return "yes";
            case Response::NO:     return "no";
            case Response::CANCEL: return "cancel";
            case Response::OK:     return "ok";
            case Response::NONE:   break;
        }
        return "";
    }

    bool Offers(Response r) const {
        return std::find(offered.begin(), offered.end(), r) != offered.end();
    }

public:
    void SetType(Type t) override { type = t; }
    void SetTitle(std::string) override {}
    void SetMessage(std::string s) override { message = s; }
    void SetDescription(std::string s) override { description = s; }
    void AddButton(std::string, Response response, bool) override {
        offered.push_back(response);
    }

    Response RunModal() override {
        std::string text = message;
        if(!description.empty()) text += "\n" + description;

        if(type != Type::QUESTION) {
            (type == Type::ERROR ? current->errors : current->messages).push_back(text);
            return Response::OK;
        }

        for(Response r : offered) {
            if(Name(r) == current->Get("answer")) {
                current->messages.push_back(text + "\n(answered: " + Name(r) + ")");
                return r;
            }
        }
        // Nobody chose, so do whatever changes the least.
        Response r = Offers(Response::CANCEL) ? Response::CANCEL : Response::NO;
        std::string options;
        for(Response o : offered) options += (options.empty() ? "" : ", ") + Name(o);
        text += "\n(answered: " + Name(r) + "; to choose, repeat with answer set to one of: " +
                options + ")";
        (r == Response::CANCEL ? current->errors : current->messages).push_back(text);
        return r;
    }
};

class FileDialogStandIn final : public Platform::FileDialog {
    bool isSave;

public:
    FileDialogStandIn(bool isSave) : isSave(isSave) {}

    void SetTitle(std::string) override {}
    void SetCurrentName(std::string) override {}
    Platform::Path GetFilename() override {
        return Platform::Path::From(current->Get("path"));
    }
    void SetFilename(Platform::Path) override {}
    void SuggestFilename(Platform::Path) override {}
    void AddFilter(std::string, std::vector<std::string>) override {}
    void FreezeChoices(Platform::SettingsRef, const std::string &) override {}
    void ThawChoices(Platform::SettingsRef, const std::string &) override {}

    bool RunModal() override {
        Platform::Path path = GetFilename();
        if(path.IsEmpty()) return Fail("This needs a file; give its path.");
        current->usedPath = true;
        if(!path.IsAbsolute()) return Fail("The path must be absolute.");
        if(isSave && FileExists(path) && current->Get("overwrite") != "1") {
            return Fail("The file '" + path.raw + "' already exists; "
                        "set overwrite to replace it.");
        }
        return true;
    }
};

Platform::MessageDialogRef InterceptMessageDialog() {
    if(!current) return NULL;
    return std::make_shared<MessageDialogStandIn>();
}

Platform::FileDialogRef InterceptFileDialog(bool isSave) {
    if(!current) return NULL;
    return std::make_shared<FileDialogStandIn>(isSave);
}

//-----------------------------------------------------------------------------
// Names for things in the sketch: a letter for the kind, and the handle.
//-----------------------------------------------------------------------------

static std::string Id(hGroup h)      { return ssprintf("g%x", h.v); }
static std::string Id(hRequest h)    { return ssprintf("r%x", h.v); }
static std::string Id(hEntity h)     { return ssprintf("e%x", h.v); }
static std::string Id(hConstraint h) { return ssprintf("c%x", h.v); }

// Find an entity or constraint. The name of a request means its main entity.
static bool Find(const std::string &id, Entity **e, Constraint **c) {
    *e = NULL;
    *c = NULL;
    char *end = NULL;
    uint32_t v = id.size() > 1 ? (uint32_t)strtoul(id.c_str() + 1, &end, 16) : 0;
    if(end && *end == '\0') {
        if(id[0] == 'e') {
            *e = SK.entity.FindByIdNoOops(hEntity { v });
        } else if(id[0] == 'r') {
            *e = SK.entity.FindByIdNoOops(hRequest { v }.entity(0));
        } else if(id[0] == 'c') {
            *c = SK.constraint.FindByIdNoOops(hConstraint { v });
        }
    }
    if(*e || *c) return true;
    return Fail("There is no entity, request or constraint '" + id + "'.");
}

// A point is x,y,z, or just two coordinates in the active workplane.
static bool ParsePoint(const std::string &s, Vector *p) {
    std::vector<std::string> parts = Split(s, ',');
    double v[3] = {};
    bool okay = (parts.size() == 2 || parts.size() == 3);
    for(size_t i = 0; okay && i < parts.size(); i++) {
        okay = ParseNumber(parts[i], &v[i]);
    }
    if(!okay) return Fail("'" + s + "' is not a point; give 2 or 3 coordinates.");

    *p = Vector::From(v[0], v[1], v[2]);
    if(parts.size() == 2) {
        if(!SS.GW.LockedInWorkplane()) {
            return Fail("No workplane is active, so points need 3 coordinates.");
        }
        Entity *w = SK.GetEntity(SS.GW.ActiveWorkplane());
        *p = w->WorkplaneGetOffset()
                 .Plus(w->Normal()->NormalU().ScaledBy(v[0]))
                 .Plus(w->Normal()->NormalV().ScaledBy(v[1]));
    }
    return true;
}

//-----------------------------------------------------------------------------
// Describing the sketch
//-----------------------------------------------------------------------------

static const char *EntityTypeName(const Entity &e) {
    if(e.IsPoint()) return "point";
    if(e.IsNormal()) return "normal";
    if(e.IsFace()) return "face";
    switch(e.type) {
        case Entity::Type::WORKPLANE:       return "workplane";
        case Entity::Type::LINE_SEGMENT:    return "line";
        case Entity::Type::CUBIC:           return "spline";
        case Entity::Type::CUBIC_PERIODIC:  return "closed_spline";
        case Entity::Type::CIRCLE:          return "circle";
        case Entity::Type::ARC_OF_CIRCLE:   return "arc";
        case Entity::Type::TTF_TEXT:        return "text";
        case Entity::Type::IMAGE:           return "image";
        default:                            return "distance";
    }
}

// The entity's points, with where they are
static std::string DescribePoints(const Entity &e) {
    Object points;
    for(hEntity hp : e.point) {
        if(hp.v == 0) break;
        points.Add(Id(hp), Coordinates(SK.GetEntity(hp)->PointGetNum()));
    }
    return points.Json();
}

static std::string DescribeEntity(const Entity &e) {
    if(e.IsPoint()) return Coordinates(e.PointGetNum());
    if(e.IsNormal()) return Coordinates(e.NormalN());
    Object o;
    if(e.IsFace()) {
        o.Add("at", Coordinates(e.FaceGetPointNum()));
        o.Add("normal", Coordinates(e.FaceGetNormalNum().WithMagnitude(1)));
        return o.Json();
    }
    o.Add("points", DescribePoints(e));
    if(e.normal.v) o.Add("normal", Quote(Id(e.normal)));
    if(e.IsCircle()) o.Add("radius", Number(e.CircleGetRadiusNum()));
    if(!e.str.empty()) o.Add("text", Quote(e.str));
    if(e.construction) o.Add("construction", Bool(true));
    return o.Json();
}

// Roughly where an entity is, to sort by distance
static Vector PlaceOf(const Entity &e) {
    if(e.IsPoint()) return e.PointGetNum();
    if(e.IsFace()) return e.FaceGetPointNum();
    Vector sum = {};
    int n = 0;
    for(hEntity hp : e.point) {
        if(hp.v == 0) break;
        sum = sum.Plus(SK.GetEntity(hp)->PointGetNum());
        n++;
    }
    return n ? sum.ScaledBy(1.0 / n) : sum;
}

static std::string DescribeConstraint(const Constraint &c) {
    Object o;
    // Leave out the handle, which comes first.
    std::string name = c.DescriptionString();
    o.Add("type", Quote(name.substr(name.find('-') + 1)));
    if(c.HasLabel()) o.Add("label", Quote(c.Label()));
    if(c.HasExpression()) o.Add("expression", Quote(c.expression));
    if(c.reference) o.Add("reference", Bool(true));
    std::vector<std::string> on;
    for(hEntity he : { c.ptA, c.ptB, c.entityA, c.entityB, c.entityC, c.entityD }) {
        if(he.v) on.push_back(Quote(Id(he)));
    }
    o.Add("on", Array(on));
    return o.Json();
}

static const char *SolveResultName(const Group &g) {
    switch(g.solved.how) {
        case SolveResult::OKAY:                     return "okay";
        case SolveResult::DIDNT_CONVERGE:           return "unsolvable constraints";
        case SolveResult::REDUNDANT_OKAY:           return "redundant constraints";
        case SolveResult::REDUNDANT_DIDNT_CONVERGE: return "unsolvable and redundant constraints";
        case SolveResult::TOO_MANY_UNKNOWNS:        return "too many unknowns";
        case SolveResult::UNKNOWN_NAME:             return "unknown parameter name";
    }
    return "unknown";
}

static std::string DescribeGroup(Group &g) {
    Object o;
    o.Add("id", Quote(Id(g.h))).Add("name", Quote(g.DescriptionString()));
    if(g.IsSolvedOkay()) {
        o.Add("dof", ssprintf("%d", g.solved.dof));
    } else {
        o.Add("solve", Quote(SolveResultName(g)));
        std::vector<std::string> remove;
        for(hConstraint hc : g.solved.remove) remove.push_back(Quote(Id(hc)));
        o.Add("remove_one_of", Array(remove));
    }
    if(g.polyError.how != PolyError::GOOD) {
        static const char *const ERRORS[] = {
            "", "contour not closed", "points not coplanar", "contour self-intersects",
            "zero-length edge"
        };
        o.Add("contour_problem", Quote(ERRORS[(int)g.polyError.how]));
    }
    if(g.booleanFailed) o.Add("boolean_failed", Bool(true));
    if(!g.visible) o.Add("hidden", Bool(true));
    return o.Json();
}

// A client pays for everything that it reads, so there is a limit to how much
// of each type we list, in bytes; more if it asked for just some types.
static const size_t LIST_LIMIT        = 1500;
static const size_t LIST_LIMIT_CHOSEN = 8000;

struct Listed {
    std::string id, json;
    double      order;
};

// As many as fit, in order; and note how many don't.
static std::string List(const std::string &type, std::vector<Listed> list, size_t start,
                        size_t limit, Object *omitted) {
    std::stable_sort(list.begin(), list.end(),
                     [](const Listed &a, const Listed &b) { return a.order < b.order; });
    Object items;
    size_t i = std::min(start, list.size());
    for(size_t first = i; i < list.size(); i++) {
        // But at least one, so that starting from there makes progress.
        if(i > first && items.Size() + list[i].json.size() > limit) break;
        items.Add(list[i].id, list[i].json);
    }
    if(i < list.size()) omitted->Add(type, ssprintf("%d", (int)(list.size() - i)));
    return items.Json();
}

static bool DescribeIds(const std::vector<std::string> &ids, Object *reply) {
    Object entities, constraints;
    for(const std::string &id : ids) {
        Entity *e;
        Constraint *c;
        if(!Find(id, &e, &c)) return false;
        if(c) {
            constraints.Add(id, DescribeConstraint(*c));
        } else {
            Object o;
            o.Add("group", Quote(Id(e->group)));
            o.Add(EntityTypeName(*e), DescribeEntity(*e));
            entities.Add(Id(e->h), o.Json());
        }
    }
    reply->Add("entities", entities.Json()).Add("constraints", constraints.Json());
    return true;
}

static bool Describe(Object *reply) {
    static const std::vector<std::string> TYPES = {
        "line", "arc", "circle", "spline", "closed_spline", "text", "image", "workplane",
        "face", "normal", "point"
    };

    if(current->Has("ids")) return DescribeIds(Split(current->Get("ids"), ','), reply);

    hGroup hg = SS.GW.activeGroup;
    std::string which = current->Get("group");
    if(!which.empty()) {
        hg.v = 0;
        for(Group &g : SK.group) {
            if(Id(g.h) == which) hg = g.h;
        }
        if(hg.v == 0) return Fail("There is no group '" + which + "'.");
    }

    std::vector<std::string> chosen = Split(current->Get("types"), ',');
    for(const std::string &type : chosen) {
        if(type != "constraint" && std::find(TYPES.begin(), TYPES.end(), type) == TYPES.end()) {
            std::string all = "constraint";
            for(const std::string &t : TYPES) all += ", " + t;
            return Fail("There is no type '" + type + "'; the types are: " + all + ".");
        }
    }
    auto isChosen = [&](const std::string &type) {
        return chosen.empty() || std::find(chosen.begin(), chosen.end(), type) != chosen.end();
    };

    double start = 0;
    if(current->Has("start") && (!ParseNumber(current->Get("start"), &start) || start < 0)) {
        return Fail("The start must be a number, from 0.");
    }
    Vector near;
    bool haveNear = current->Has("near");
    if(haveNear && !ParsePoint(current->Get("near"), &near)) return false;

    std::map<std::string, std::vector<Listed>> lists;
    std::set<uint32_t> shown;
    if(chosen.empty()) {
        // Curves show their points, so don't repeat those.
        for(Entity &e : SK.entity) {
            if(e.group != hg || e.IsPoint() || e.IsNormal() || e.IsFace() || e.IsDistance()) {
                continue;
            }
            for(hEntity hp : e.point) shown.insert(hp.v);
        }
    }
    for(Entity &e : SK.entity) {
        if(e.group != hg || e.IsDistance() || (e.IsPoint() && shown.count(e.h.v))) continue;
        std::string type = EntityTypeName(e);
        if(!isChosen(type)) continue;
        double distance = haveNear ? PlaceOf(e).Minus(near).Magnitude() : 0;
        lists[type].push_back({ Id(e.h), DescribeEntity(e), distance });
    }
    std::vector<Listed> constraints;
    for(Constraint &c : SK.constraint) {
        if(c.group != hg || !isChosen("constraint")) continue;
        // Those with a value first, since they are the most interesting.
        constraints.push_back({ Id(c.h), DescribeConstraint(c), c.HasLabel() ? 0.0 : 1.0 });
    }

    if(chosen.empty()) {
        std::vector<std::string> groups, parameters, selection;
        for(hGroup h : SK.groupOrder) {
            groups.push_back(DescribeGroup(*SK.GetGroup(h)));
        }
        for(Request &r : SK.request) {
            if(r.group != hg || !(r.IsNamedParam() || r.IsLinkParam())) continue;
            Object o;
            o.Add("name", Quote(r.str));
            o.Add("value", Number(SK.GetParam(r.NamedParam())->val));
            if(r.HasExpression()) o.Add("expression", Quote(r.expression));
            parameters.push_back(o.Json());
        }
        for(GraphicsWindow::Selection &s : SS.GW.selection) {
            selection.push_back(Quote(s.entity.v ? Id(s.entity) : Id(s.constraint)));
        }

        reply->Add("file", Quote(SS.saveFile.raw));
        reply->Add("unsaved", Bool(SS.unsaved));
        reply->Add("dimension_units", Quote(SS.UnitName()));
        reply->Add("groups", Array(groups));
        reply->Add("active_group", Quote(Id(SS.GW.activeGroup)));
        reply->Add("active_workplane",
                   SS.GW.LockedInWorkplane() ? Quote(Id(SS.GW.ActiveWorkplane())) : "null");
        reply->Add("view_right", Coordinates(SS.GW.projRight));
        reply->Add("view_up", Coordinates(SS.GW.projUp));
        reply->Add("selection", Array(selection));
        reply->Add("parameters", Array(parameters));
    }

    size_t limit = chosen.empty() ? LIST_LIMIT : LIST_LIMIT_CHOSEN;
    Object entities, omitted;
    for(const std::string &type : TYPES) {
        if(lists[type].empty()) continue;
        entities.Add(type, List(type, lists[type], (size_t)start, limit, &omitted));
    }
    std::string constraintList =
        List("constraint", constraints, (size_t)start, limit, &omitted);

    reply->Add("described_group", Quote(Id(hg)));
    reply->Add("entities", entities.Json());
    reply->Add("constraints", constraintList);
    if(omitted.Json() != "{}") reply->Add("omitted", omitted.Json());
    return true;
}

//-----------------------------------------------------------------------------
// Making an image
//-----------------------------------------------------------------------------

static bool Render(const Platform::Path &path) {
    static const struct {
        const char *name;
        Vector      right, up;
    } VIEWS[] = {
        { "top",       { 1, 0, 0 },          { 0, 0, -1 }              },
        { "bottom",    { 1, 0, 0 },          { 0, 0, 1 }               },
        { "left",      { 0, 0, 1 },          { 0, 1, 0 }               },
        { "right",     { 0, 0, -1 },         { 0, 1, 0 }               },
        { "front",     { 1, 0, 0 },          { 0, 1, 0 }               },
        { "back",      { -1, 0, 0 },         { 0, 1, 0 }               },
        { "isometric", { 0.707, 0, -0.707 }, { -0.408, 0.816, -0.408 } },
    };

    GraphicsWindow &gw = SS.GW;
    const Vector right = gw.projRight, up = gw.projUp, offset = gw.offset;
    const double scale = gw.scale;

    Camera camera = gw.GetCamera();
    camera.pixelRatio = 1;
    camera.gridFit    = true;

    std::string view = current->Get("view");
    bool found = view.empty() || view == "current";
    if(!found) {
        for(const auto &v : VIEWS) {
            if(view != v.name) continue;
            found = true;
            gw.projRight = v.right.WithMagnitude(1);
            gw.projUp    = v.up.WithMagnitude(1);
        }
        if(!found) return Fail("There is no view '" + view + "'.");

        camera.width     = 1000;
        camera.height    = 750;
        camera.projRight = gw.projRight;
        camera.projUp    = gw.projUp;
        gw.scale         = gw.ZoomToFit(camera);
        camera.scale     = gw.scale;
        camera.offset    = gw.offset;
    }

    // This is only for the window's own canvas; without it, everything is drawn.
    std::shared_ptr<BatchCanvas> persistentCanvas = std::move(gw.persistentCanvas);
    gw.persistentCanvas = NULL;

    CairoPixmapRenderer canvas;
    canvas.antialias = true;
    canvas.SetLighting(gw.GetLighting());
    canvas.SetCamera(camera);
    canvas.Init();
    canvas.StartFrame();
    gw.Draw(&canvas);
    canvas.FlushFrame();
    canvas.FinishFrame();
    bool written = canvas.ReadFrame()->WritePng(path, /*flip=*/true);
    canvas.Clear();

    // Leave the user's own view alone.
    gw.persistentCanvas = std::move(persistentCanvas);
    gw.projRight = right;
    gw.projUp    = up;
    gw.offset    = offset;
    gw.scale     = scale;
    gw.Invalidate(/*clearPersistent=*/true);

    return written || Fail("Couldn't write to '" + path.raw + "'.");
}

//-----------------------------------------------------------------------------
// Selecting, and running menu commands
//-----------------------------------------------------------------------------

static bool Select() {
    std::vector<std::string> ids = Split(current->Get("ids"), ',');
    for(const std::string &id : ids) {
        Entity *e;
        Constraint *c;
        if(!Find(id, &e, &c)) return false;
    }

    SS.GW.ClearSelection();
    for(const std::string &id : ids) {
        Entity *e;
        Constraint *c;
        Find(id, &e, &c);
        if(e) {
            SS.GW.MakeSelected(e->h);
        } else {
            SS.GW.MakeSelected(c->h);
        }
    }
    return true;
}

static bool RemoveSplinePoint() {
    SS.GW.GroupSelection();
    auto const &gs = SS.GW.gs;
    if(gs.points != 1 || gs.n != 1 || !SS.GW.CanRemoveSplinePoint(gs.point[0])) {
        return Fail("Select one point that a spline passes through, other than its ends.");
    }
    SS.GW.RemoveSplinePoint(gs.point[0]);
    return true;
}

// Whether to go ahead with a command, if it would leave the current sketch.
// Work can't be brought back once it is discarded, so only the user does that.
static bool MayLeaveSketch(Command command) {
    if(command != Command::NEW && command != Command::OPEN && command != Command::EXIT) {
        return true;
    }
    if(SS.unsaved) {
        return Fail("The sketch has unsaved changes. Use the command 'save' first; or, if "
                    "they aren't wanted, ask the user to discard them, by choosing "
                    "File -> New in SolveSpace.");
    }
    if(command == Command::OPEN && !current->Get("path").empty()) {
        Platform::Path backup = Platform::Path::From(current->Get("path"))
                                    .WithExtension(SolveSpaceUI::BACKUP_EXT);
        std::string answer = current->Get("answer");
        if(FileExists(backup) && answer != "yes" && answer != "no") {
            return Fail("There is a backup of this file with changes that were never saved. "
                        "Ask the user whether to open that instead, and repeat this with "
                        "answer 'yes' for the backup; or 'no' for the file itself, which "
                        "loses the backup once it is saved.");
        }
    }
    return true;
}

static bool RunCommand(Object *reply) {
    static const std::string REMOVE_SPLINE_POINT = "remove_spline_point";

    std::string name = current->Get("name");
    auto commands = GraphicsWindow::NamedCommands();
    if(name.empty()) {
        std::vector<std::string> names;
        for(const auto &c : commands) names.push_back(c.first);
        names.push_back(REMOVE_SPLINE_POINT);
        reply->Add("commands", Strings(names));
        return true;
    }
    if(name == REMOVE_SPLINE_POINT) return RemoveSplinePoint();

    for(const auto &c : commands) {
        if(c.first != name) continue;
        if(!MayLeaveSketch(c.second)) return false;

        SS.GW.ActivateCommand(c.second);

        if(SS.GW.pending.operation == GraphicsWindow::Pending::COMMAND) {
            SS.GW.ClearPending();
            return Fail("This command waits for the mouse; draw with 'add' instead.");
        }
        if(!SS.screenshotFile.IsEmpty()) {
            // This would be written when the window is next drawn, which is
            // too late to say how it went.
            Platform::Path path = SS.screenshotFile;
            SS.screenshotFile.Clear();
            Render(path);
        }
        if(current->Has("path") && !current->usedPath && current->errors.empty()) {
            current->messages.push_back("This command did not use the path.");
        }
        return true;
    }
    return Fail("There is no command '" + name + "'; "
                "leave out the name to list the commands.");
}

//-----------------------------------------------------------------------------
// Drawing, and changing values
//-----------------------------------------------------------------------------

static void Place(hEntity he, Vector p) {
    SK.GetEntity(he)->PointForceTo(p);
}

static hRequest AddRequest(Request::Type type) {
    hRequest hr = SS.GW.AddRequest(type, /*rememberForUndo=*/false);
    if(current->Get("construction") == "1") {
        SK.GetRequest(hr)->construction = true;
    }
    return hr;
}

// Lines through all of the points, joined where they meet
static std::vector<hRequest> AddLines(const std::vector<Vector> &p) {
    std::vector<hRequest> lines;
    for(size_t i = 0; i + 1 < p.size(); i++) {
        hRequest hr = AddRequest(Request::Type::LINE_SEGMENT);
        Place(hr.entity(1), p[i]);
        Place(hr.entity(2), p[i + 1]);
        if(i > 0) Constraint::ConstrainCoincident(lines.back().entity(2), hr.entity(1));
        lines.push_back(hr);
    }
    if(p.size() > 3 && p.front().Equals(p.back())) {
        Constraint::ConstrainCoincident(lines.back().entity(2), lines.front().entity(1));
    }
    return lines;
}

static bool SetConstraintText(hConstraint hc, const std::string &text) {
    SS.GW.constraintBeingEdited = hc;
    SS.GW.EditControlDone(text);
    return current->errors.empty();
}

static bool AddText(const std::vector<Vector> &p, bool image) {
    Platform::Path file;
    if(image && !SS.ReloadLinkedImage(SS.saveFile, &file, /*canCancel=*/true)) return false;
    if(!image && current->Get("text").empty()) return Fail("Give the text.");

    SS.UndoRemember();
    hRequest hr = AddRequest(image ? Request::Type::IMAGE : Request::Type::TTF_TEXT);
    Request *r = SK.GetRequest(hr);
    double aspectRatio = 0;
    if(image) {
        r->file = file;
        r->construction = true;
        std::shared_ptr<Pixmap> pixmap = SS.images[file];
        if(pixmap) aspectRatio = (double)pixmap->width / (double)pixmap->height;
    } else {
        r->str  = current->Get("text");
        r->font = Platform::embeddedFont;
        aspectRatio = SS.fonts.AspectRatio(r->font, r->str, /*kerning=*/false);
    }
    if(EXACT(aspectRatio == 0)) aspectRatio = 1;

    // The left side is given, from top to bottom, and the width follows.
    Vector n = SK.GetEntity(SS.GW.ActiveWorkplane())->Normal()->NormalN();
    Vector width = p[0].Minus(p[1]).Cross(n).ScaledBy(aspectRatio);
    Place(hr.entity(1), p[0]);
    Place(hr.entity(2), p[1]);
    Place(hr.entity(3), p[1].Plus(width));
    Place(hr.entity(4), p[0].Plus(width));
    return true;
}

static void ForgetLastUndo() {
    SS.undo.write = WRAP(SS.undo.write - 1, SolveSpaceUI::MAX_UNDO);
    SS.undo.cnt--;
    SS.UndoClearState(&(SS.undo.d[SS.undo.write]));
    SS.UndoEnableMenus();
}

static bool AddLabel(Vector at, Constraint::Type type) {
    if(current->Get("text").empty()) return Fail("Give the text.");
    Constraint c = {};
    c.group       = SS.GW.activeGroup;
    c.workplane   = SS.GW.ActiveWorkplane();
    c.type        = type;
    c.disp.offset = at;
    if(type == Constraint::Type::COMMENT) {
        c.comment = current->Get("text");
        Constraint::AddConstraint(&c);
        return true;
    }
    hConstraint hc = Constraint::AddConstraint(&c);
    bool okay = SetConstraintText(hc, current->Get("text"));
    // Don't leave a relation that says nothing.
    if(!okay) SK.constraint.RemoveById(hc);
    // If okay, then this is the state with an empty relation, between the two
    // steps; and if not, then nothing has changed.
    ForgetLastUndo();
    return okay;
}

static bool AddSplinePoint(Vector p) {
    SS.GW.GroupSelection();
    auto const &gs = SS.GW.gs;
    if(gs.entities != 1 || gs.n != 1 || !gs.entity[0].isFromRequest() ||
       gs.cubics + gs.periodicCubics != 1) {
        return Fail("Select one spline first.");
    }
    SS.GW.AddSplinePoint(gs.entity[0].request(), SS.GW.ProjectPoint(p), p);
    return true;
}

static bool Add() {
    static const struct Shape {
        const char *name;
        size_t      min, max;
        // Whether it must (1) or must not (-1) be drawn in a workplane
        int         inWorkplane;
        const char *points;
    } SHAPES[] = {
        { "point",         1, 1,   0,  "1 point"                                              },
        { "line",          2, 500, 0,  "2 or more points"                                     },
        { "rectangle",     2, 2,   1,  "2 opposite corners"                                   },
        { "circle",        1, 1,   0,  "1 point, the center"                                  },
        { "arc",           3, 3,   1,  "3 points: center, start, end (anticlockwise)"         },
        { "spline",        4, MAX_POINTS_IN_ENTITY, 0,
          "4 or more points: start, its handle, any points between, handle of the end, end"   },
        { "closed_spline", 3, MAX_POINTS_IN_ENTITY, 0, "3 or more points"                     },
        { "workplane",     1, 1,   -1, "1 point, the origin"                                  },
        { "text",          2, 2,   1,  "2 points: top left, bottom left"                      },
        { "image",         2, 2,   1,  "2 points: top left, bottom left"                      },
        { "comment",       1, 1,   0,  "1 point"                                              },
        { "relation",      1, 1,   0,  "1 point"                                              },
        { "spline_point",  1, 1,   0,  "1 point"                                              },
    };

    std::string type = current->Get("type");
    const Shape *shape = NULL;
    for(const Shape &s : SHAPES) {
        if(type == s.name) shape = &s;
    }
    if(!shape) return Fail("There is no shape '" + type + "'.");

    std::vector<Vector> p;
    for(const std::string &s : Split(current->Get("points"), ';')) {
        Vector v;
        if(!ParsePoint(s, &v)) return false;
        p.push_back(v);
    }
    if(p.size() < shape->min || p.size() > shape->max) {
        return Fail("A " + type + " needs " + shape->points + ".");
    }
    if(shape->inWorkplane == 1 && !SS.GW.LockedInWorkplane()) {
        return Fail("A " + type + " can only be drawn in a workplane.");
    }
    if(shape->inWorkplane == -1 && SS.GW.LockedInWorkplane()) {
        return Fail("Sketching in a workplane already; use the command "
                    "'anywhere_in_3d' before creating a new workplane.");
    }

    if(type == "text" || type == "image") return AddText(p, type == "image");
    if(type == "comment")  return AddLabel(p[0], Constraint::Type::COMMENT);
    if(type == "relation") return AddLabel(p[0], Constraint::Type::RELATION);
    if(type == "spline_point") return AddSplinePoint(p[0]);

    double radius = 0;
    if(type == "circle" && (!ParseNumber(current->Get("radius"), &radius) || radius <= 0)) {
        return Fail("A circle needs a radius greater than zero.");
    }

    SS.UndoRemember();
    if(type == "point") {
        Place(AddRequest(Request::Type::DATUM_POINT).entity(0), p[0]);
    } else if(type == "line") {
        AddLines(p);
    } else if(type == "rectangle") {
        Entity *w = SK.GetEntity(SS.GW.ActiveWorkplane());
        Vector u = w->Normal()->NormalU();
        Vector across = u.ScaledBy(p[1].Minus(p[0]).Dot(u));
        std::vector<hRequest> sides = AddLines({
            p[0], p[0].Plus(across), p[1], p[1].Minus(across), p[0]
        });
        for(size_t i = 0; i < sides.size(); i++) {
            Constraint::Constrain(
                (i % 2) ? Constraint::Type::VERTICAL : Constraint::Type::HORIZONTAL,
                Entity::NO_ENTITY, Entity::NO_ENTITY, sides[i].entity(0));
        }
    } else if(type == "circle" || type == "workplane") {
        bool circle = (type == "circle");
        hRequest hr = AddRequest(circle ? Request::Type::CIRCLE : Request::Type::WORKPLANE);
        Place(hr.entity(1), p[0]);
        // This faces the screen, or does nothing if in a workplane.
        SK.GetEntity(hr.entity(32))->NormalForceTo(
            Quaternion::From(SS.GW.projRight, SS.GW.projUp));
        if(circle) SK.GetEntity(hr.entity(64))->DistanceForceTo(radius);
    } else if(type == "arc") {
        hRequest hr = AddRequest(Request::Type::ARC_OF_CIRCLE);
        for(int i = 0; i < 3; i++) Place(hr.entity(i + 1), p[i]);
    } else {
        bool closed = (type == "closed_spline");
        hRequest hr = AddRequest(closed ? Request::Type::CUBIC_PERIODIC : Request::Type::CUBIC);
        SK.GetRequest(hr)->extraPoints = (int)(p.size() - shape->min);
        // Make the extra points.
        SS.GenerateAll(SolveSpaceUI::Generate::REGEN);
        for(size_t i = 0; i < p.size(); i++) Place(hr.entity((int)i + 1), p[i]);
    }

    Group *g = SK.GetGroup(SS.GW.activeGroup);
    g->visible = true;
    if(g->type != Group::Type::DRAWING_3D && g->type != Group::Type::DRAWING_WORKPLANE) {
        current->messages.push_back("The active group is not a sketch, so this is "
                                    "construction geometry. For geometry to extrude, make a "
                                    "new sketch group first.");
    }
    return true;
}

static bool Set() {
    Entity *e;
    Constraint *c;
    if(!Find(current->Get("id"), &e, &c)) return false;
    std::string value = current->Get("value");

    if(c) {
        if(!c->HasLabel()) return Fail("This constraint has no value.");
        if(c->reference) {
            return Fail("This is a reference dimension, which only measures; use the "
                        "command 'toggle_reference_dim' first.");
        }
        return SetConstraintText(c->h, value);
    }

    if(e->IsPoint()) {
        Vector p;
        if(!ParsePoint(value, &p)) return false;
        if(!e->CanBeDragged()) return Fail("This point can't be moved.");
        SS.UndoRemember();
        e->PointForceTo(p);
    } else if(e->type == Entity::Type::CIRCLE && e->h.isFromRequest()) {
        double radius;
        if(!ParseNumber(value, &radius) || radius <= 0) {
            return Fail("Give a radius greater than zero.");
        }
        SS.UndoRemember();
        SK.GetEntity(e->distance)->DistanceForceTo(radius);
    } else if(e->type == Entity::Type::NORMAL_IN_3D) {
        // The two axes in the plane that it is normal to
        std::vector<std::string> axes = Split(value, ';');
        Vector u, v;
        if(axes.size() != 2 || !ParsePoint(axes[0], &u) || !ParsePoint(axes[1], &v) ||
           u.Cross(v).Magnitude() < LENGTH_EPS) {
            return Fail("Give two vectors for a normal: its right and up directions.");
        }
        SS.UndoRemember();
        u = u.WithMagnitude(1);
        v = v.Minus(u.ScaledBy(v.Dot(u))).WithMagnitude(1);
        e->NormalForceTo(Quaternion::From(u, v));
    } else {
        return Fail("Only dimensions, comments, relations, points, circles and "
                    "normals in 3d can be set.");
    }
    SS.MarkGroupDirtyByEntity(e->h);
    return true;
}

//-----------------------------------------------------------------------------
// The text window
//-----------------------------------------------------------------------------

struct PanelLink { int row, col; };

// The panel as it was last sent to the client, along with what each link does;
// the numbers that it knows are for this.
static std::string shownPanel;

static std::string PanelState(const std::string &text, const std::vector<PanelLink> &links) {
    std::string state = text;
    for(const PanelLink &l : links) {
        state += ssprintf("%x ", SS.TW.meta[l.row][l.col].data);
    }
    return state;
}

static std::string PanelText(std::vector<PanelLink> *links) {
    static const std::map<uint32_t, const char *> SYMBOLS = {
        { 0xe000, "[ ]" }, { 0xe001, "[x]" }, { 0xe002, "( )" }, { 0xe003, "(x)" },
        { 0xe008, "locked" }, { 0xe009, "unlocked" }
    };

    TextWindow &tw = SS.TW;
    std::string text;
    for(int r = 0; r < tw.rows; r++) {
        std::string line;
        bool inLink = false;
        for(int c = 0; c < TextWindow::MAX_COLS; c++) {
            const auto &m = tw.meta[r][c];
            bool isLink = (m.link != TextWindow::NOT_A_LINK && m.f != NULL);
            if(inLink) {
                const auto &before = tw.meta[r][c - 1];
                if(!isLink || m.link != before.link || m.f != before.f ||
                   m.data != before.data) {
                    line += "}";
                    inLink = false;
                }
            }
            if(isLink && !inLink) {
                line += ssprintf("{%d:", (int)links->size());
                links->push_back({ r, c });
                inLink = true;
            }
            uint32_t chr = tw.text[r][c];
            auto it = SYMBOLS.find(chr);
            if(it != SYMBOLS.end()) {
                line += it->second;
            } else if(chr < 0x80) {
                line += (chr < ' ') ? ' ' : (char)chr;
            } else if(chr < 0x800) {
                line += (char)(0xc0 | (chr >> 6));
                line += (char)(0x80 | (chr & 0x3f));
            } else if(chr < 0x10000) {
                line += (char)(0xe0 | (chr >> 12));
                line += (char)(0x80 | ((chr >> 6) & 0x3f));
                line += (char)(0x80 | (chr & 0x3f));
            }
        }
        if(inLink) line += "}";
        line.erase(line.find_last_not_of(' ') + 1);
        text += line + "\n";
    }
    text += "\nIcons:";
    std::vector<std::string> icons = TextWindow::IconTooltips();
    for(size_t i = 0; i < icons.size(); i++) {
        text += ssprintf(" {%d:%s}", (int)(links->size() + i), icons[i].c_str());
    }
    return text;
}

static bool Panel(Object *reply) {
    TextWindow &tw = SS.TW;
    std::vector<PanelLink> links;
    std::string click = current->Get("click");
    bool okay = true;

    tw.Show();
    if(!click.empty()) {
        std::string text = PanelText(&links);
        std::string state = PanelState(text, links);
        if(state != shownPanel) {
            // The same number, or even the same words, could now mean
            // something else, like deleting another group.
            shownPanel = state;
            reply->Add("panel", Quote(text));
            return Fail("Nothing was clicked, since the panel has changed since you last read "
                        "it. This is how it is now.");
        }
        size_t colon = click.find(':');
        double number;
        if(colon == std::string::npos || !ParseNumber(click.substr(0, colon), &number) ||
           text.find("{" + click + "}") == std::string::npos) {
            return Fail("There is no link {" + click + "}. Give all of the text between the "
                        "braces, including the number.");
        }
        size_t i = (size_t)number;

        tw.edit.meaning = TextWindow::Edit::NOTHING;
        if(i >= links.size()) {
            TextWindow::ClickIcon(i - links.size());
        } else {
            // The edit control is shown in the hovered row.
            tw.hoveredRow = links[i].row;
            tw.hoveredCol = links[i].col;
            const auto &m = tw.meta[links[i].row][links[i].col];
            m.f(m.link, m.data);
        }

        if(tw.edit.meaning != TextWindow::Edit::NOTHING) {
            if(current->Has("text")) {
                tw.EditControlDone(current->Get("text"));
            } else {
                okay = Fail("That link edits a value; repeat with the new value as text.");
            }
            tw.HideEditControl();
            tw.edit.meaning = TextWindow::Edit::NOTHING;
        } else if(current->Has("text")) {
            current->messages.push_back("That link did not take any text.");
        }
        SS.GW.Invalidate();
        SS.Refresh();
        tw.Show();
    }

    links.clear();
    std::string text = PanelText(&links);
    shownPanel = PanelState(text, links);
    reply->Add("panel", Quote(text));
    return okay;
}

//-----------------------------------------------------------------------------
// Backups, since a client is likelier than a user to try something that makes
// the program crash. For a sketch that has a file, this is the same file as for
// autosave, so the user is offered it when they next open the sketch.
//-----------------------------------------------------------------------------

// The backup of a sketch that has no file yet, if we made one
static Platform::Path untitledBackup;

static void RemoveUntitledBackup() {
    if(untitledBackup.IsEmpty()) return;
    RemoveFile(untitledBackup);
    untitledBackup.Clear();
}

static bool ChooseUntitledBackup() {
    std::string dir;
    if(const char *cache = getenv("XDG_CACHE_HOME")) dir = cache;
    if(dir.empty()) {
        const char *home = getenv("HOME");
        if(!home || !*home) return false;
        dir = std::string(home) + "/.cache";
    }
    mkdir(dir.c_str(), 0700);
    dir += "/solvespace";
    mkdir(dir.c_str(), 0700);

    char name[64];
    time_t now = time(NULL);
    strftime(name, sizeof(name), "/unsaved-%Y%m%d-%H%M%S", localtime(&now));
    untitledBackup = Platform::Path::From(dir + name + ssprintf("-%d.slvs", (int)getpid()));
    return true;
}

// Save the sketch as it is before a request, if there is anything to lose.
static void Backup(Object *reply) {
    static int64_t nextTime;

    if(!SS.unsaved || !SS.saveFile.IsEmpty()) RemoveUntitledBackup();
    if(!SS.unsaved) return;

    Platform::Path path;
    if(!SS.saveFile.IsEmpty()) {
        path = SS.saveFile.WithExtension(SolveSpaceUI::BACKUP_EXT);
    } else {
        if(untitledBackup.IsEmpty() && !ChooseUntitledBackup()) return;
        path = untitledBackup;
    }

    // Saving regenerates everything; so if that is slow, then do this less
    // often, to spend no more than about a tenth of the time on it.
    int64_t start = GetMilliseconds();
    if(start >= nextTime || !FileExists(path)) {
        // The request itself can go ahead even if this fails.
        std::vector<std::string> errors = std::move(current->errors);
        current->errors.clear();
        if(!SS.SaveToFile(path)) {
            current->messages.push_back("Couldn't save a backup.");
        }
        current->errors = std::move(errors);
        nextTime = GetMilliseconds() + 10*(GetMilliseconds() - start);
    }
    reply->Add("backup", Quote(path.raw));
}

//-----------------------------------------------------------------------------
// Handling a request
//-----------------------------------------------------------------------------

static std::set<std::string> AllIds() {
    std::set<std::string> ids;
    for(Group &g : SK.group)           ids.insert(Id(g.h));
    for(Request &r : SK.request)       ids.insert(Id(r.h));
    for(Constraint &c : SK.constraint) ids.insert(Id(c.h));
    return ids;
}

static bool UserIsBusy() {
    return UserDialogOpen() || SS.GW.context.active ||
           SS.GW.pending.operation != GraphicsWindow::Pending::NONE ||
           SS.GW.window->IsEditorVisible() || SS.TW.window->IsEditorVisible();
}

static bool Dispatch(Object *reply) {
    const std::string &action = current->action;
    if(action == "describe") return Describe(reply);
    if(action == "render") return Render(Platform::Path::From(current->Get("path")));

    if(UserIsBusy()) {
        return Fail("The user is in the middle of something in SolveSpace, like drawing, "
                    "typing a value or answering a dialog box. Try again when they are done.");
    }

    // Don't bother if this only looks at something.
    if(action != "select" && !(action == "panel" && !current->Has("click")) &&
       !(action == "command" && !current->Has("name"))) {
        Backup(reply);
    }

    std::set<std::string> before = AllIds();
    if(action != "select" && current->Has("ids")) {
        // Select in the same request, so that the user can't change it between.
        if(!Select()) return false;
        SS.Refresh();
    }
    bool okay;
    if(action == "select") {
        okay = Select();
    } else if(action == "command") {
        // Some commands, like those that measure the volume, use the mesh for
        // the display. That is only made when the window is next drawn, and
        // this request might have come before then.
        SK.GetGroup(SS.GW.activeGroup)->GenerateDisplayItems();
        okay = RunCommand(reply);
    } else if(action == "add") {
        okay = Add();
    } else if(action == "set") {
        okay = Set();
    } else if(action == "panel") {
        okay = Panel(reply);
    } else {
        okay = Fail("There is no action '" + action + "'.");
    }
    // Do now what would otherwise wait for a timer, so that we can report it.
    SS.Refresh();

    if(action != "select") {
        std::vector<std::string> created, deleted, problems;
        std::set<std::string> after = AllIds();
        std::set_difference(after.begin(), after.end(), before.begin(), before.end(),
                            std::back_inserter(created));
        std::set_difference(before.begin(), before.end(), after.begin(), after.end(),
                            std::back_inserter(deleted));
        for(Group &g : SK.group) {
            if(!g.IsSolvedOkay() || g.booleanFailed) problems.push_back(DescribeGroup(g));
        }
        if(!created.empty()) reply->Add("created", Strings(created));
        if(!deleted.empty()) reply->Add("deleted", Strings(deleted));
        if(!problems.empty()) reply->Add("problems", Array(problems));
        reply->Add("group", DescribeGroup(*SK.GetGroup(SS.GW.activeGroup)));
    }
    return okay;
}

static std::string HandleRequest(const std::string &line) {
    Call request;
    std::vector<std::string> fields = Split(line, '\t');
    if(!fields.empty()) request.action = fields[0];
    for(size_t i = 1; i < fields.size(); i++) {
        size_t equals = fields[i].find('=');
        if(equals == std::string::npos) continue;
        request.args[fields[i].substr(0, equals)] = Unescape(fields[i].substr(equals + 1));
    }

    current = &request;
    Object reply;
    bool okay = Dispatch(&reply) && request.errors.empty();
    current = NULL;

    reply.Add("ok", Bool(okay));
    if(!request.errors.empty()) reply.Add("errors", Strings(request.errors));
    if(!request.messages.empty()) reply.Add("messages", Strings(request.messages));
    return reply.Json() + "\n";
}

//-----------------------------------------------------------------------------
// The socket
//-----------------------------------------------------------------------------

static const unsigned RETRY_INTERVAL = 2000;  // ms
static const size_t   MAX_REQUEST    = 1 << 20;
static const size_t   MAX_CLIENTS    = 8;

// Nothing here may wait for a client, since that would freeze the window.
struct Client {
    int                   fd;
    std::string           request;
    std::string           reply;
    std::shared_ptr<void> watch;

    ~Client() {
        watch.reset();
        close(fd);
    }
};

static int                                listener = -1;
static std::shared_ptr<void>              listenerWatch;
static std::list<std::shared_ptr<Client>> clients;
static std::string                        problem;

static void Accept();

static bool SocketAddress(sockaddr_un *address) {
    // Only this directory is sure to be private to the user.
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if(!dir || !*dir) {
        problem = "XDG_RUNTIME_DIR is not set";
        return false;
    }
    std::string path = std::string(dir) + "/solvespace-mcp.sock";
    *address = {};
    address->sun_family = AF_UNIX;
    if(path.size() >= sizeof(address->sun_path)) {
        problem = "XDG_RUNTIME_DIR is too long";
        return false;
    }
    strcpy(address->sun_path, path.c_str());
    return true;
}

static void Listen() {
    problem.clear();
    sockaddr_un address;
    if(!SocketAddress(&address)) return;

    // Another window might be listening already; or it might have crashed, and
    // left the socket behind.
    // If it is too busy to take another connection (EAGAIN), then don't wait.
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if(fd >= 0 && (connect(fd, (sockaddr *)&address, sizeof(address)) == 0 ||
                   errno == EAGAIN)) {
        close(fd);
        problem = "in use by another window";
        return;
    }
    if(fd >= 0) close(fd);
    unlink(address.sun_path);

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if(fd < 0 || bind(fd, (sockaddr *)&address, sizeof(address)) != 0 ||
       chmod(address.sun_path, 0600) != 0 || listen(fd, 8) != 0) {
        problem = strerror(errno);
        if(fd >= 0) close(fd);
        return;
    }
    listener = fd;
    listenerWatch = WatchFile(fd, /*forWriting=*/false, Accept);
}

static void Send(std::shared_ptr<Client> client) {
    ssize_t n = send(client->fd, client->reply.data(), client->reply.size(), MSG_NOSIGNAL);
    if(n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if(n > 0) client->reply.erase(0, (size_t)n);
    if(n < 0 || client->reply.empty()) clients.remove(client);
}

static void Receive(std::shared_ptr<Client> client) {
    if(current) return;
    char buffer[4096];
    ssize_t n = recv(client->fd, buffer, sizeof(buffer), 0);
    if(n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if(n > 0) client->request.append(buffer, (size_t)n);
    if(n <= 0 || client->request.size() > MAX_REQUEST || !SS.allowMcp) {
        clients.remove(client);
        return;
    }
    if(client->request.back() != '\n') return;
    client->request.pop_back();

    client->reply = HandleRequest(client->request);
    // Most replies can be sent at once; otherwise, continue when there is room.
    std::weak_ptr<Client> weak = client;
    client->watch = WatchFile(client->fd, /*forWriting=*/true, [weak] {
        if(auto client = weak.lock()) Send(client);
    });
    Send(client);
}

static void Accept() {
    if(current) return;
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if(fd < 0) return;
    // A client sends its request at once, so the oldest of many is stuck.
    if(clients.size() >= MAX_CLIENTS) clients.pop_front();

    auto client = std::make_shared<Client>();
    client->fd = fd;
    std::weak_ptr<Client> weak = client;
    client->watch = WatchFile(fd, /*forWriting=*/false, [weak] {
        if(auto client = weak.lock()) Receive(client);
    });
    clients.push_back(client);
}

void Update() {
    if(SS.allowMcp && listener < 0) {
        std::string before = problem;
        Listen();
        if(problem != before) SS.ScheduleShowTW();
        if(listener < 0) {
            static Platform::TimerRef retryTimer;
            if(!retryTimer) {
                retryTimer = Platform::CreateTimer();
                retryTimer->onTimeout = Update;
            }
            retryTimer->RunAfter(RETRY_INTERVAL);
        }
    } else if(!SS.allowMcp && listener >= 0) {
        sockaddr_un address;
        if(SocketAddress(&address)) unlink(address.sun_path);
        listenerWatch.reset();
        close(listener);
        listener = -1;
    }
}

void Exiting() {
    // By now the user has saved the sketch, or chosen not to.
    RemoveUntitledBackup();
    SS.allowMcp = false;
    Update();
}

std::string StatusString() {
    if(!SS.allowMcp) return "";
    if(listener < 0) return "not available: " + problem;
    return "waiting for requests";
}

}
}

#endif
