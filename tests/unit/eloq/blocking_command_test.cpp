#include <brpc/controller.h>
#include <sys/socket.h>
#include <unistd.h>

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

/**
 * Lets brpc handle the signal that asks the process to quit.
 *
 * brpc installs its handler only once, on the first query, and only keeps
 * running if it finds the default handler there. Catch2 installs its own for
 * each test case, which reports the signal as a crash.
 */
void LetBrpcHandleQuitSignal()
{
    static const auto brpc_handler = []
    {
        std::signal(SIGINT, SIG_DFL);
        brpc::IsAskedToQuit();
        return std::signal(SIGINT, SIG_DFL);
    }();
    std::signal(SIGINT, brpc_handler);
}
}  // namespace

// Before the test of the shutdown, which cannot be undone in this process.
TEST_CASE("A client that leaves ends the wait of its command", "[blocking]")
{
    ReplyRecorder out;
    LetBrpcHandleQuitSignal();

    int fds[2];
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    const int server_side = fds[0];
    const int client_side = fds[1];

    auto [pop_ok, pop] =
        EloqKV::ParseBLPopCommand({"blpop", "list1", "list2", "0"}, &out);
    REQUIRE(pop_ok);
    pop.client_fd_ = server_side;
    StartWaiting(pop, {&pop.vct_cmd_[0], &pop.vct_cmd_[1]});

    // These two get an element, one before and one after the client has left.
    auto [early_ok, early] =
        EloqKV::ParseBLPopCommand({"blpop", "list3", "0"}, &out);
    REQUIRE(early_ok);
    early.client_fd_ = server_side;
    StartWaiting(early, {&early.vct_cmd_[0]});
    auto [late_ok, late] =
        EloqKV::ParseBLPopCommand({"blpop", "list3", "0"}, &out);
    REQUIRE(late_ok);
    late.client_fd_ = server_side;
    StartWaiting(late, {&late.vct_cmd_[0]});
    auto [move_ok, move] = EloqKV::ParseBLMoveCommand(
        {"blmove", "source", "target", "left", "right", "0"}, &out);
    REQUIRE(move_ok);
    move.client_fd_ = server_side;
    StartWaiting(move, {move.sour_cmd_.get()});

    // Input that the server has not read yet does not hide that a client is
    // there, nor that it has left.
    REQUIRE(write(client_side, "ping", 4) == 4);
    REQUIRE_FALSE(pop.IsExpired());
    REQUIRE_FALSE(move.IsExpired());

    early.vct_cmd_[0].result_.err_code_ = EloqKV::RD_OK;
    early.vct_cmd_[0].result_.ret_ = 1;
    REQUIRE_FALSE(early.ForwardResult());
    REQUIRE(early.HandleMiddleResult());

    close(client_side);

    REQUIRE(pop.IsExpired());
    REQUIRE(pop.ForwardResult());
    REQUIRE_FALSE(pop.HandleMiddleResult());
    REQUIRE_FALSE(pop.IsPassed());
    pop.OutputResult(&out);
    REQUIRE(out.reply_ == "error UNBLOCKED the client closed the connection");

    // The list has an element now, but it is not popped.
    late.vct_cmd_[0].result_.err_code_ = EloqKV::RD_OK;
    late.vct_cmd_[0].result_.ret_ = 1;
    REQUIRE_FALSE(late.ForwardResult());
    REQUIRE_FALSE(late.HandleMiddleResult());
    REQUIRE_FALSE(late.IsPassed());

    move.sour_cmd_->result_.err_code_ = EloqKV::RD_OK;
    move.sour_cmd_->result_.ret_ = 1;
    REQUIRE_FALSE(move.ForwardResult());
    REQUIRE_FALSE(move.HandleMiddleResult());
    REQUIRE_FALSE(move.IsPassed());

    close(server_side);
}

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

    LetBrpcHandleQuitSignal();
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
