#include "orbit/tasks.h"

#include <windows.h>
#include <objbase.h>
#include <taskschd.h>

#include <cwctype>
#include <stdexcept>

#include <winrt/base.h>

#include "orbit/winutil.h"

#pragma comment(lib, "taskschd.lib")

namespace orbit::tasks {
namespace {

struct Bstr {
    BSTR b = nullptr;
    Bstr() = default;
    explicit Bstr(const std::wstring& s) : b(SysAllocString(s.c_str())) {}
    ~Bstr() {
        if (b) SysFreeString(b);
    }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    std::wstring str() const { return b ? std::wstring(b, SysStringLen(b)) : std::wstring(); }
};

struct Var {
    VARIANT v;
    Var() { VariantInit(&v); }
    explicit Var(LONG i) {
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = i;
    }
    explicit Var(const std::wstring& s) {
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(s.c_str());
    }
    ~Var() { VariantClear(&v); }
    Var(const Var&) = delete;
    Var& operator=(const Var&) = delete;
};

[[noreturn]] void fail(HRESULT hr, const char* what) {
    if (hr == E_ACCESSDENIED) throw std::runtime_error("admin");
    char buf[32];
    snprintf(buf, sizeof buf, " (%#010x)", static_cast<unsigned>(hr));
    throw std::runtime_error(std::string(what) + buf);
}

winrt::com_ptr<ITaskService> service() {
    win::com_thread();
    winrt::com_ptr<ITaskService> svc;
    HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(svc.put()));
    if (FAILED(hr)) fail(hr, "Task Scheduler isn't available");
    Var a, b, c, d;
    hr = svc->Connect(a.v, b.v, c.v, d.v);
    if (FAILED(hr)) fail(hr, "couldn't connect to Task Scheduler");
    return svc;
}

std::pair<std::wstring, std::wstring> split(const std::wstring& path) {
    size_t cut = path.find_last_of(L'\\');
    std::wstring folder = cut == std::wstring::npos || cut == 0 ? L"\\" : path.substr(0, cut);
    return {folder, cut == std::wstring::npos ? path : path.substr(cut + 1)};
}

void walk(ITaskFolder* folder, std::vector<ExecTask>& out) {
    Bstr fp;
    folder->get_Path(&fp.b);
    std::wstring p = fp.str();
    for (auto& c : p) c = static_cast<wchar_t>(std::towlower(c));
    if (p.rfind(L"\\microsoft", 0) == 0) return;
    winrt::com_ptr<IRegisteredTaskCollection> tasks;
    if (SUCCEEDED(folder->GetTasks(TASK_ENUM_HIDDEN, tasks.put()))) {
        LONG n = 0;
        tasks->get_Count(&n);
        for (LONG i = 1; i <= n; ++i) {
            winrt::com_ptr<IRegisteredTask> t;
            Var idx(i);
            if (FAILED(tasks->get_Item(idx.v, t.put()))) continue;
            winrt::com_ptr<ITaskDefinition> def;
            winrt::com_ptr<IActionCollection> acts;
            if (FAILED(t->get_Definition(def.put())) || FAILED(def->get_Actions(acts.put()))) continue;
            LONG an = 0;
            acts->get_Count(&an);
            for (LONG j = 1; j <= an; ++j) {
                winrt::com_ptr<IAction> a;
                if (FAILED(acts->get_Item(j, a.put()))) continue;
                auto ex = a.try_as<IExecAction>();
                if (!ex) continue;
                Bstr exe, args, path;
                ex->get_Path(&exe.b);
                ex->get_Arguments(&args.b);
                t->get_Path(&path.b);
                out.push_back({path.str(), exe.str(), args.str()});
                break;
            }
        }
    }
    winrt::com_ptr<ITaskFolderCollection> subs;
    if (SUCCEEDED(folder->GetFolders(0, subs.put()))) {
        LONG n = 0;
        subs->get_Count(&n);
        for (LONG i = 1; i <= n; ++i) {
            winrt::com_ptr<ITaskFolder> sub;
            Var idx(i);
            if (SUCCEEDED(subs->get_Item(idx.v, sub.put()))) walk(sub.get(), out);
        }
    }
}

}  // namespace

std::vector<ExecTask> exec_tasks() {
    std::vector<ExecTask> out;
    try {
        auto svc = service();
        winrt::com_ptr<ITaskFolder> root;
        Bstr slash(L"\\");
        if (SUCCEEDED(svc->GetFolder(slash.b, root.put()))) walk(root.get(), out);
    } catch (const std::exception&) {
    }
    return out;
}

std::wstring task_xml(const std::wstring& path) {
    try {
        auto svc = service();
        auto [folder_path, name] = split(path);
        winrt::com_ptr<ITaskFolder> folder;
        winrt::com_ptr<IRegisteredTask> t;
        Bstr fp(folder_path), n(name);
        if (FAILED(svc->GetFolder(fp.b, folder.put())) || FAILED(folder->GetTask(n.b, t.put()))) return {};
        Bstr xml;
        if (FAILED(t->get_Xml(&xml.b))) return {};
        return xml.str();
    } catch (const std::exception&) {
        return {};
    }
}

void delete_task(const std::wstring& path) {
    auto svc = service();
    auto [folder_path, name] = split(path);
    winrt::com_ptr<ITaskFolder> folder;
    Bstr fp(folder_path), n(name);
    HRESULT hr = svc->GetFolder(fp.b, folder.put());
    if (FAILED(hr)) fail(hr, "couldn't open its Task Scheduler folder");
    hr = folder->DeleteTask(n.b, 0);
    if (FAILED(hr)) fail(hr, "Task Scheduler refused");
}

std::string check_xml(const std::wstring& xml) {
    auto svc = service();
    winrt::com_ptr<ITaskDefinition> def;
    HRESULT hr = svc->NewTask(0, def.put());
    if (FAILED(hr)) return "Task Scheduler refused a new task";
    Bstr x(xml);
    hr = def->put_XmlText(x.b);
    if (FAILED(hr)) {
        char buf[64];
        snprintf(buf, sizeof buf, "the XML was refused (%#010x)", static_cast<unsigned>(hr));
        return buf;
    }
    return "";
}

void register_task(const std::wstring& path, const std::wstring& xml) {
    auto svc = service();
    auto [folder_path, name] = split(path);
    winrt::com_ptr<ITaskDefinition> def;
    HRESULT hr = svc->NewTask(0, def.put());
    if (FAILED(hr)) fail(hr, "Task Scheduler refused the task");
    Bstr x(xml);
    hr = def->put_XmlText(x.b);
    if (FAILED(hr)) fail(hr, "the saved task couldn't be read");
    winrt::com_ptr<IPrincipal> pr;
    TASK_LOGON_TYPE logon = TASK_LOGON_INTERACTIVE_TOKEN;
    Bstr user;
    if (SUCCEEDED(def->get_Principal(pr.put()))) {
        pr->get_LogonType(&logon);
        pr->get_UserId(&user.b);
    }
    if (logon == TASK_LOGON_PASSWORD || logon == TASK_LOGON_INTERACTIVE_TOKEN_OR_PASSWORD)
        throw std::runtime_error("it ran with a saved password, so it has to be set up again in Task Scheduler");
    winrt::com_ptr<ITaskFolder> folder;
    Bstr fp(folder_path), root_path(L"\\");
    if (FAILED(svc->GetFolder(fp.b, folder.put()))) {
        winrt::com_ptr<ITaskFolder> root;
        hr = svc->GetFolder(root_path.b, root.put());
        if (FAILED(hr)) fail(hr, "couldn't open Task Scheduler");
        Var sddl;
        hr = root->CreateFolder(fp.b, sddl.v, folder.put());
        if (FAILED(hr)) fail(hr, "Task Scheduler refused the folder");
    }
    winrt::com_ptr<IRegisteredTask> reg;
    Var u(user.str()), pw, sddl;
    Bstr n(name);
    hr = folder->RegisterTaskDefinition(n.b, def.get(), TASK_CREATE_OR_UPDATE, user.str().empty() ? pw.v : u.v, pw.v,
                                        logon, sddl.v, reg.put());
    if (FAILED(hr)) fail(hr, "Task Scheduler refused the task");
}

}  // namespace orbit::tasks
