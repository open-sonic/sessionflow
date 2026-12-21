// Edits a project and autosaves it until it is killed, for the crash recovery test.
// Usage: sessionflow_test_autosave_writer <project file>

#include "support/autosave_writer.hpp"
#include "model/autosave.hpp"

#include <chrono>
#include <thread>

using namespace sessionflow;

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        return 2;
    }
    Autosave autosave(argv[1], test::autosaveWriterInterval);

    // Stops on its own if the test never kills it, so it can't outlive a failed test run.
    const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    Project project;
    for (int edit = 1; std::chrono::steady_clock::now() < giveUp; ++edit)
    {
        project = test::autosaveWriterEdit(project, edit);
        autosave.update(project);
        std::this_thread::sleep_for(test::autosaveWriterEditPeriod);
    }
    return 1;
}
