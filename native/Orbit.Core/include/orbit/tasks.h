#pragma once
// Task Scheduler for the leftover finder and undo: list tasks that run a program, save one as XML,
// delete it, register it again from that XML.
#include <string>
#include <vector>

namespace orbit::tasks {

struct ExecTask {
    std::wstring path;   // "\\Folder\\Name"
    std::wstring exe, args;
};
// Every task with a program action, outside Windows' own \Microsoft folder.
std::vector<ExecTask> exec_tasks();

std::wstring task_xml(const std::wstring& path);                // "" when it can't be read
void delete_task(const std::wstring& path);                    // throws std::runtime_error ("admin")
// Registers the task from saved XML under its old path. Throws std::runtime_error.
void register_task(const std::wstring& path, const std::wstring& xml);
// Whether Task Scheduler takes this XML (read into a new task; nothing is registered): "" when it
// does, else why not.
std::string check_xml(const std::wstring& xml);

}  // namespace orbit::tasks
