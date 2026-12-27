#include <brpc/controller.h>

#include <csignal>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "output_handler.h"
#include "redis_command.h"

// After the brpc headers, whose inline functions use brpc's own CHECK.
#undef CHECK
#include <catch2/catch_all.hpp>

namespace
{
/** Records the kind and the text of the last reply. */
class ReplyRecorder : public EloqKV::OutputHandler
{
public:
    void OnBool(bool) override
    {
        reply_ = "bool";
    }
    void OnString(std::string_view str) override
    {
        reply_ = "string " + std::string(str);
    }
    void OnInt(int64_t) override
    {
        reply_ = "int";
    }
    void OnArrayStart(unsigned) override
    {
        reply_ = "array";
    }
    void OnArrayEnd() override
    {
    }
    void OnNil() override
    {
        reply_ = "nil";
    }
    void OnStatus(std::string_view str) override
    {
        reply_ = "status " + std::string(str);
    }
    void OnError(std::string_view str) override
    {
        reply_ = "error " + std::string(str);
    }
    void OnFormatError(const char *, ...) override
    {
        reply_ = "error";
    }

    std::string reply_;  ///< The last reply.
};

/**
 * Runs the steps before the wait, as if the lists were empty.
 *
 * @param cmd The command, ends up in the step that waits.
 * @param pops The command's pop of each list.
 */
void StartWaiting(EloqKV::RedisMultiObjectCommand &cmd,
                  const std::vector<EloqKV::BlockLPopCommand *> &pops)
{
    for (EloqKV::BlockLPopCommand *pop : pops)
    {
        REQUIRE_FALSE(cmd.IsExpired());
        pop->result_.err_code_ = EloqKV::RD_OK;
        pop->result_.ret_ = 0;
        REQUIRE(cmd.HandleMiddleResult());
        cmd.IncrSteps();
    }
}
}  // namespace

TEST_CASE("A shutdown ends the wait of blocked commands", "[blocking]")
{
    ReplyRecorder out;

    auto [pop_ok, pop] =
        EloqKV::ParseBLPopCommand({"blpop", "list1", "list2", "0"}, &out);
    REQUIRE(pop_ok);
    StartWaiting(pop, {&pop.vct_cmd_[0], &pop.vct_cmd_[1]});

    auto [move_ok, move] = EloqKV::ParseBLMoveCommand(
        {"blmove", "source", "target", "left", "right", "0"}, &out);
    REQUIRE(move_ok);
    StartWaiting(move, {move.sour_cmd_.get()});

    // Another command, which gets an element at the time of the shutdown.
    auto [late_ok, late] =
        EloqKV::ParseBLPopCommand({"blpop", "list3", "0"}, &out);
    REQUIRE(late_ok);
    StartWaiting(late, {&late.vct_cmd_[0]});

    // Catch2 reports the signal that brpc raises as a crash, unless brpc finds
    // the default handler when it installs its own on the first query.
    std::signal(SIGINT, SIG_DFL);
    REQUIRE_FALSE(pop.IsExpired());
    REQUIRE_FALSE(move.IsExpired());

    brpc::AskToQuit();

    // Both give up without an element, and say why.
    REQUIRE(pop.IsExpired());
    REQUIRE(pop.ForwardResult());
    REQUIRE_FALSE(pop.HandleMiddleResult());
    pop.OutputResult(&out);
    REQUIRE(out.reply_ == "error UNBLOCKED the server is shutting down");

    out.reply_.clear();
    REQUIRE(move.IsExpired());
    REQUIRE(move.ForwardResult());
    REQUIRE_FALSE(move.HandleMiddleResult());
    move.OutputResult(&out);
    REQUIRE(out.reply_ == "error UNBLOCKED the server is shutting down");

    // An element that has arrived is still popped, in the step after the wait.
    late.vct_cmd_[0].result_.err_code_ = EloqKV::RD_OK;
    late.vct_cmd_[0].result_.ret_ = 1;
    REQUIRE_FALSE(late.ForwardResult());
    REQUIRE(late.HandleMiddleResult());
    late.IncrSteps();
    REQUIRE_FALSE(late.IsExpired());
}
