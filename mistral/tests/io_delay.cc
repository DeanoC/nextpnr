#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include "gtest/gtest.h"
#include "io_delay.h"
#include "log.h"
#include "jsonwrite.h"
#include "json_frontend.h"
#include "timing.h"

USING_NEXTPNR_NAMESPACE

// Synthetic architecture models exercise the common timing graph without
// inventing production Cyclone V pad characterization.
class IoBoundaryTestContext : public Context
{
  public:
    using Context::Context;
    dict<std::pair<IdString, bool>, std::vector<RegisteredIoTiming>> boundary_models;
    dict<IdString, std::vector<PrimitiveClockRequirement>> clock_models;
    bool native_models = false;
    bool routed_ranges = false;
    dict<CellPortKey, DelayQuad> route_models;
    bool useRoutedDelayRanges() const override { return routed_ranges || Arch::useRoutedDelayRanges(); }
    bool getArcDelayOverride(const NetInfo *net, const PortRef &sink, DelayQuad &delay) const override
    {
        auto found = route_models.find(CellPortKey(sink));
        if (found == route_models.end()) return Arch::getArcDelayOverride(net,sink,delay);
        delay = found->second;
        return true;
    }
    std::vector<PrimitiveClockRequirement> getPrimitiveClockRequirements(const CellInfo *cell) const override
    {
        auto found = clock_models.find(cell->name);
        return found == clock_models.end() ? (native_models ? Arch::getPrimitiveClockRequirements(cell)
                                                            : std::vector<PrimitiveClockRequirement>{}) : found->second;
    }
    std::vector<RegisteredIoTiming> getRegisteredIoTiming(const CellInfo *cell, IdString pad, bool input) const override
    {
        auto found = boundary_models.find(std::make_pair(cell->name, input));
        if (native_models) return Arch::getRegisteredIoTiming(cell, pad, input);
        return pad == id_PAD && found != boundary_models.end() ? found->second : std::vector<RegisteredIoTiming>{};
    }
};

class IoDelayTest : public ::testing::Test
{
  protected:
    std::unique_ptr<Context> ctx;
    NetInfo *clock;
    CellInfo *input, *output, *capture, *launch, *bidir;

    NetInfo *net(const std::string &name) { return ctx->createNet(ctx->id(name)); }

    void port(const std::string &name, PortType type, NetInfo *net)
    {
        PortInfo info;
        info.name = ctx->id(name); info.type = type; info.net = net;
        ctx->ports[info.name] = info;
    }

    CellInfo *ff(const std::string &name)
    {
        auto *cell = ctx->createCell(ctx->id(name), id_MISTRAL_FF);
        for (auto pin : {id_CLK, id_ENA, id_ACLR, id_SCLR, id_SLOAD, id_SDATA, id_DATAIN}) cell->addInput(pin);
        cell->addOutput(id_Q);
        cell->connectPort(id_CLK, clock);
        cell->pin_data[id_ENA].state = PIN_1;
        cell->pin_data[id_ACLR].state = PIN_1;
        cell->pin_data[id_SCLR].state = PIN_0;
        cell->pin_data[id_SLOAD].state = PIN_0;
        cell->connectPort(id_Q, net(name + "$q"));
        return cell;
    }

    void sdc(const std::string &text)
    {
        std::istringstream stream(text);
        ctx->read_sdc(stream);
    }

    void SetUp() override
    {
        ArchArgs args; args.device = "5CSEBA6U23I7";
        ctx = std::make_unique<IoBoundaryTestContext>(args);
        ctx->settings[ctx->id("target_freq")] = 1e8;
        net("$PACKER_GND_NET"); net("$PACKER_VCC_NET");
        clock = net("clock");
        port("clk", PORT_IN, clock);
        input = ctx->createCell(ctx->id("input_pad"), id_MISTRAL_IB);
        input->addInput(id_PAD); input->addOutput(id_O);
        input->connectPort(id_PAD, net("din$pad")); input->connectPort(id_O, net("din$data"));
        port("din", PORT_IN, input->getPort(id_PAD));
        output = ctx->createCell(ctx->id("output_pad"), id_MISTRAL_OB);
        output->addInput(id_I); output->addOutput(id_PAD);
        output->connectPort(id_PAD, net("dout$pad"));
        port("dout", PORT_OUT, output->getPort(id_PAD));
        capture = ff("capture"); capture->connectPort(id_DATAIN, input->getPort(id_O));
        launch = ff("launch"); output->connectPort(id_I, launch->getPort(id_Q));
        bidir = ctx->createCell(ctx->id("dq_pad"), id_MISTRAL_IO);
        bidir->addInout(id_PAD); bidir->addInput(id_I); bidir->addInput(id_OE); bidir->addOutput(id_O);
        bidir->connectPort(id_PAD, net("dq$pad")); bidir->connectPort(id_O, net("dq$data"));
        bidir->connectPort(id_I, launch->getPort(id_Q)); bidir->connectPort(id_OE, launch->getPort(id_Q));
        port("dq[0]", PORT_INOUT, bidir->getPort(id_PAD));
        ctx->assignArchInfo();
        sdc("create_clock -period 10 -name memory [get_ports clk]\n");
    }

    CriticalPath find_path(const TimingResult &result, CellInfo *sink)
    {
        for (const auto &entry : result.clock_paths)
            if (entry.second.segments.back().to.first == sink->name) return entry.second;
        for (const auto &entry : result.xclock_paths)
            if (entry.segments.back().to.first == sink->name) return entry;
        ADD_FAILURE() << "Missing path to " << sink->name.str(ctx.get());
        return {};
    }

    void registered_boundaries()
    {
        bidir->type = id_MISTRAL_SDRIO;
        for (auto param : {"IOREG_IN", "IOREG_OUT", "IOREG_OE"}) bidir->params[ctx->id(param)] = 1;
        for (auto pin : {id_CLK, id_CLKIN}) {
            bidir->addInput(pin);
            bidir->connectPort(pin, clock);
        }
        auto &models = static_cast<IoBoundaryTestContext *>(ctx.get())->boundary_models;
        TimingClockingInfo read{}; read.clock_port = id_CLKIN; read.edge = RISING_EDGE;
        read.setup = DelayPair(200); read.hold = DelayPair(100);
        models[{bidir->name, true}].push_back({ctx->id("rise"), read});
        read.edge = FALLING_EDGE; read.setup = DelayPair(300); read.hold = DelayPair(150);
        models[{bidir->name, true}].push_back({ctx->id("fall"), read});
        TimingClockingInfo write{}; write.clock_port = id_CLK; write.edge = RISING_EDGE;
        write.clockToQ = DelayQuad(100, 500);
        models[{bidir->name, false}].push_back({ctx->id("data"), write});
        write.clockToQ = DelayQuad(300, 900);
        models[{bidir->name, false}].push_back({ctx->id("oe"), write});
        clock->clkconstr->high = DelayPair(4000); clock->clkconstr->low = DelayPair(6000);
        sdc("set_input_delay -clock memory -min 1 [get_ports {dq[*]}]\n"
            "set_input_delay -clock memory -max 3 [get_ports {dq[*]}]\n"
            "set_output_delay -clock memory -min -1 [get_ports {dq[*]}]\n"
            "set_output_delay -clock memory -max 4 [get_ports {dq[*]}]\n");
        ctx->assignArchInfo();
    }

    CellPortKey boundary_key(const char *direction, const char *channel, bool local)
    {
        return CellPortKey(bidir->name, ctx->id(std::string("PAD$timing$") + direction + "$" + channel +
                                               (local ? "$register" : "$external")));
    }
};

TEST_F(IoDelayTest, InputBudgetAndExternalDelayReport)
{
    sdc("set_input_delay -clock [get_clocks memory] -min 1 [get_ports din]\n"
        "set_input_delay -clock memory -max 3 [get_ports din]\n");
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    auto info = ctx->getPortClockingInfo(capture, id_DATAIN, 0);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(capture->name, id_DATAIN)), 10000 - 3000 - info.setup.maxDelay());
    auto path = find_path(timing.get_timing_result(), capture);
    ASSERT_FALSE(path.segments.empty());
    EXPECT_EQ(path.segments.front().type, CriticalPath::Segment::Type::SOURCE);
    EXPECT_EQ(path.segments.front().delay, 3000);
    EXPECT_EQ(path.max_delay, 10000);
    timing.set_route_delay(CellPortKey(capture->name, id_DATAIN), DelayPair(200, 900));
    timing.run(false);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(capture->name, id_DATAIN)), 10000 - 3000 - 900 - info.setup.maxDelay());
    EXPECT_GT(timing.get_criticality(CellPortKey(capture->name, id_DATAIN)), 0);
}

TEST_F(IoDelayTest, OutputSetupAndNegativeMinimumHold)
{
    sdc("set_output_delay -clock memory -min -2 [get_ports dout]\n"
        "set_output_delay -clock memory -max 4 [get_ports dout]\n");
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    auto info = ctx->getPortClockingInfo(launch, id_Q, 0);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(output->name, id_I)), 10000 - info.clockToQ.maxDelay() - 4000);
    auto path = find_path(timing.get_timing_result(), output);
    ASSERT_FALSE(path.segments.empty());
    EXPECT_EQ(path.segments.back().delay, 4000);
    EXPECT_EQ(path.segments.back().type, CriticalPath::Segment::Type::SETUP);
    const auto &holds = timing.get_timing_result().min_delay_violations;
    ASSERT_EQ(holds.size(), 1);
    EXPECT_EQ(holds[0].segments.back().delay, -2000);
    EXPECT_EQ(holds[0].segments.back().type, CriticalPath::Segment::Type::HOLD);
}

TEST_F(IoDelayTest, ExternalClockAdjustmentsHaveLogicalTerminalsWithoutPhysicalClockRoutes)
{
    sdc("set_output_delay -clock memory -min -2 [get_ports dout]\n"
        "set_output_delay -clock memory -max 4 [get_ports dout]\n");
    TimingAnalyser timing(ctx.get()); timing.with_clock_skew = true; timing.setup(false, false, true);
    timing.set_route_delay(CellPortKey(launch->name, id_CLK), DelayPair(500, 700));
    timing.run(false, false, false, true);
    auto path = find_path(timing.get_timing_result(), output);
    ASSERT_FALSE(path.segments.empty());
    EXPECT_EQ(path.segments.front().type, CriticalPath::Segment::Type::CLK_SKEW);
    EXPECT_EQ(path.segments.front().delay, 700);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(output->name, id_I)),
              10000 - ctx->getPortClockingInfo(launch, id_Q, 0).clockToQ.maxDelay() - 4000 - 700);
    auto check = [&](const CriticalPath &report) {
        for (const auto &segment : report.segments) {
            if (segment.type != CriticalPath::Segment::Type::CLK_SKEW &&
                segment.type != CriticalPath::Segment::Type::CLK_TO_CLK) continue;
            EXPECT_EQ(segment.from, std::make_pair(launch->name, id_CLK));
            EXPECT_EQ(segment.to, std::make_pair(output->name, id_I));
            EXPECT_EQ(segment.net, IdString());
        }
    };
    check(path);
    ASSERT_FALSE(timing.get_timing_result().min_delay_violations.empty());
    for (const auto &hold : timing.get_timing_result().min_delay_violations) check(hold);
}

TEST_F(IoDelayTest, DetailedReportPrintsIoClockTerminalsWithoutAsserting)
{
    sdc("set_output_delay -clock memory -min -2 [get_ports dout]\n"
        "set_output_delay -clock memory -max 4 [get_ports dout]\n");
    TimingAnalyser timing(ctx.get());
    timing.with_clock_skew = true;
    timing.setup(true, false, true);
    timing.set_route_delay(CellPortKey(launch->name, id_CLK), DelayPair(500, 700));
    timing.run(false, true, false, true);
    auto path = find_path(timing.get_timing_result(), output);
    ASSERT_FALSE(path.segments.empty());
    bool saw_skew = false;
    for (const auto &segment : path.segments) {
        if (segment.type != CriticalPath::Segment::Type::CLK_SKEW &&
            segment.type != CriticalPath::Segment::Type::CLK_TO_CLK)
            continue;
        saw_skew = true;
        EXPECT_NE(segment.from.second, IdString());
        EXPECT_NE(segment.to.second, IdString());
        EXPECT_EQ(segment.from, std::make_pair(launch->name, id_CLK));
        EXPECT_EQ(segment.to, std::make_pair(output->name, id_I));
        EXPECT_EQ(segment.net, IdString());
        if (segment.type == CriticalPath::Segment::Type::CLK_SKEW)
            EXPECT_EQ(segment.delay, 700);
    }
    EXPECT_TRUE(saw_skew);

    ctx->timing_result = timing.get_timing_result();
    ctx->detailed_timing_report = true;
    std::ostringstream report;
    ASSERT_NO_THROW(ctx->writeJsonReport(report));
    std::string error;
    auto json = json11::Json::parse(report.str(), error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_TRUE(json["detailed_net_timings"].is_array());
    bool json_skew = false;
    for (const auto &row : json["critical_paths"].array_items()) {
        for (const auto &segment : row["path"].array_items()) {
            const auto type = segment["type"].string_value();
            const auto from_port = segment["from"]["port"].string_value();
            const auto to_port = segment["to"]["port"].string_value();
            if (type != "clk-skew" && type != "clk-to-clk")
                continue;
            EXPECT_FALSE(from_port.empty()) << segment.dump();
            EXPECT_FALSE(to_port.empty()) << segment.dump();
            if (segment["to"]["cell"].string_value() != output->name.str(ctx.get()))
                continue;
            json_skew = true;
            EXPECT_EQ(segment["from"]["cell"].string_value(), launch->name.str(ctx.get()));
            EXPECT_EQ(from_port, "CLK");
            EXPECT_EQ(to_port, "I");
            EXPECT_EQ(segment.object_items().count("net"), 0u);
            if (type == "clk-skew")
                EXPECT_NEAR(segment["delay"].number_value(), ctx->getDelayNS(700), 1e-4);
        }
    }
    EXPECT_TRUE(json_skew);

    // Unplaced data nets have no wires. Verbose mode walks every named net, so
    // print the clock segments that used to assert and leave the data hops out.
    auto clock_segments = [](CriticalPath report) {
        report.segments.erase(std::remove_if(report.segments.begin(), report.segments.end(),
                                              [](const CriticalPath::Segment &segment) {
                                                  return segment.type == CriticalPath::Segment::Type::ROUTING;
                                              }),
                              report.segments.end());
        return report;
    };
    TimingResult printed;
    printed.clock_paths[path.clock_pair.start.clock] = clock_segments(path);
    for (const auto &hold : timing.get_timing_result().min_delay_violations)
        printed.min_delay_violations.push_back(clock_segments(hold));
    ASSERT_FALSE(printed.min_delay_violations.empty());
    ctx->verbose = true;
    struct Diagnostics
    {
        std::ostringstream stream;
        Diagnostics() { log_streams.emplace_back(&stream, LogLevel::INFO_MSG); }
        ~Diagnostics() { log_streams.pop_back(); }
    } diagnostics;
    ASSERT_NO_THROW(ctx->log_timing_results(printed, false, false, true, false));
    const auto &log = diagnostics.stream.str();
    EXPECT_NE(log.find("clk-skew"), std::string::npos) << log;
    EXPECT_NE(log.find("Sink output_pad.I\n"), std::string::npos) << log;
    EXPECT_EQ(log.find("Sink output_pad.\n"), std::string::npos) << log;
    EXPECT_EQ(log.find("prediction:"), std::string::npos) << log;
}

TEST_F(IoDelayTest, FallingReferenceUsesHalfCycleAndMatchesHoldSlack)
{
    sdc("set_input_delay -clock memory -clock_fall -min -6 [get_ports din]\n"
        "set_input_delay -clock memory -clock_fall -max 1 [get_ports din]\n");
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    auto info = ctx->getPortClockingInfo(capture, id_DATAIN, 0);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(capture->name, id_DATAIN)), 5000 - 1000 - info.setup.maxDelay());
    auto path = find_path(timing.get_timing_result(), capture);
    EXPECT_EQ(path.clock_pair.start.edge, FALLING_EDGE);
    EXPECT_EQ(path.max_delay, 5000);
    ASSERT_EQ(timing.get_timing_result().min_delay_violations.size(), 1);
}

TEST_F(IoDelayTest, ExternalInputClockSkewDoesNotClaimAClockRouteFromTheDataPort)
{
    sdc("set_input_delay -clock memory -min 1 [get_ports din]\n"
        "set_input_delay -clock memory -max 3 [get_ports din]\n");
    TimingAnalyser timing(ctx.get()); timing.with_clock_skew = true; timing.setup(false, false, true);
    timing.set_route_delay(CellPortKey(capture->name, id_CLK), DelayPair(500, 700));
    timing.run(false, false, false, true);
    auto path = find_path(timing.get_timing_result(), capture);
    ASSERT_FALSE(path.segments.empty());
    const auto &skew = path.segments.front();
    EXPECT_EQ(skew.type, CriticalPath::Segment::Type::CLK_SKEW);
    EXPECT_EQ(skew.delay, -500);
    EXPECT_EQ(skew.from, std::make_pair(input->name, id_O));
    EXPECT_EQ(skew.to, std::make_pair(capture->name, id_CLK));
    EXPECT_EQ(skew.net, IdString());
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(capture->name, id_DATAIN)),
              10000 - 3000 + 500 - ctx->getPortClockingInfo(capture, id_DATAIN, 0).setup.maxDelay());
}

TEST_F(IoDelayTest, BidirectionalDataAndOeReceiveOutputBudget)
{
    sdc("set_input_delay -clock memory 1 [get_ports {dq[*]}]\n"
        "set_output_delay -clock memory -min -1 [get_ports {dq[*]}]\n"
        "set_output_delay -clock memory -max 2 [get_ports {dq[*]}]\n");
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    auto info = ctx->getPortClockingInfo(launch, id_Q, 0);
    for (auto pin : {id_I, id_OE})
        EXPECT_EQ(timing.get_setup_slack(CellPortKey(bidir->name, pin)), 10000 - info.clockToQ.maxDelay() - 2000);
}

TEST_F(IoDelayTest, RejectsMalformedAndUnsupportedConstraints)
{
    for (const auto &command : {
             "set_input_delay -clock missing 1 [get_ports din]\n",
             "set_input_delay -clock memory 1 [get_ports missing]\n",
             "set_input_delay -clock memory 1 [get_ports {}]\n",
             "set_input_delay -clock memory 1 [get_ports dout]\n",
             "set_output_delay -clock memory 1 [get_ports din]\n",
             "set_input_delay -clock memory nan [get_ports din]\n",
             "set_input_delay -clock memory -rise 1 [get_ports din]\n",
             "set_input_delay -clock memory -add_delay 1 [get_ports din]\n",
             "set_input_delay -clock\n"}) {
        EXPECT_THROW(sdc(command), log_execution_error_exception) << command;
    }
}

TEST_F(IoDelayTest, RejectsMissingMinimumReversedBoundsAndUnrelatedClock)
{
    sdc("set_input_delay -clock memory -max 1 [get_ports din]\n");
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    sdc("set_input_delay -clock memory -min 2 [get_ports din]\n");
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    sdc("set_input_delay -clock memory -min 0 [get_ports din]\n");
    auto *other = net("unrelated"); ctx->addClock(other->name, 100);
    capture->disconnectPort(id_CLK); capture->connectPort(id_CLK, other); ctx->assignArchInfo();
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, ConstraintsSurviveJsonCheckpoint)
{
    struct Diagnostics {
        std::ostringstream stream;
        Diagnostics() { log_streams.emplace_back(&stream, LogLevel::INFO_MSG); }
        ~Diagnostics() { log_streams.pop_back(); }
    } diagnostics;
    sdc("set_input_delay -clock memory -min 1 [get_ports din]\n"
        "set_input_delay -clock memory -max 3 [get_ports din]\n");
    ctx->settings[ctx->id("synth")] = 1;
    std::ostringstream written; std::string filename = "io-delay.json";
    ASSERT_TRUE(write_json_file(written, filename, ctx.get()));
    std::string error;
    auto json = json11::Json::parse(written.str(), error);
    ASSERT_TRUE(error.empty()) << error;
    const auto &settings = json["modules"]["top"]["settings"];
    auto saved = read_io_delays(ctx.get());
    ASSERT_TRUE(settings["timing/io_delays"].is_string());
    // Reload the graph and settings into a fresh context. No cell, net, or
    // clock pointers from the first analysis may be retained.
    ctx.reset();
    ArchArgs args; args.device = "5CSEBA6U23I7";
    ctx = std::make_unique<Context>(args);
    // Unused fixture nets are not created by JSON import, but native FF
    // annotation requires them during import.
    net("$PACKER_GND_NET"); net("$PACKER_VCC_NET");
    std::istringstream incoming(written.str());
    bool loaded = false;
    ASSERT_NO_THROW(loaded = parse_json(incoming, filename, ctx.get()));
    ASSERT_TRUE(loaded);
    ASSERT_NO_THROW(ctx->assignArchInfo());
    ASSERT_TRUE(ctx->cells.count(ctx->id("capture")));
    capture = ctx->cells.at(ctx->id("capture")).get();
    EXPECT_EQ(json11::Json(read_io_delays(ctx.get())).dump(), json11::Json(saved).dump());
    auto *restored_input = ctx->cells.at(ctx->id("input_pad")).get();
    ASSERT_EQ(restored_input->getPort(id_PAD), ctx->ports.at(ctx->id("din")).net);
    ASSERT_NE(restored_input->getPort(id_O), nullptr);
    ASSERT_GT(ctx->ports.at(ctx->id("din")).net->users.entries(), 0);
    TimingAnalyser timing(ctx.get()); ASSERT_NO_THROW(timing.setup()) << diagnostics.stream.str();
    auto info = ctx->getPortClockingInfo(capture, id_DATAIN, 0);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(capture->name, id_DATAIN)), 7000 - info.setup.maxDelay());
}

TEST_F(IoDelayTest, PhaseRelatedOutputAndClockSkewUseRealWindows)
{
    auto *shifted = net("shifted");
    shifted->clkconstr = std::make_unique<ClockConstraint>(*clock->clkconstr);
    clock->clkconstr->phase_group = shifted->clkconstr->phase_group = ctx->id("pll");
    shifted->clkconstr->phase_shift = 5000;
    sdc("set_output_delay -clock shifted -min -6 [get_ports dout]\n"
        "set_output_delay -clock shifted -max 2 [get_ports dout]\n");
    TimingAnalyser timing(ctx.get()); timing.with_clock_skew = true; timing.setup(false, false, true);
    auto info = ctx->getPortClockingInfo(launch, id_Q, 0);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(output->name, id_I)), 5000 - info.clockToQ.maxDelay() - 2000);
    EXPECT_EQ(timing.get_worst_setup_slack(), 5000 - info.clockToQ.maxDelay() - 2000);
    auto path = find_path(timing.get_timing_result(), output);
    EXPECT_EQ(path.max_delay, 5000);
    const auto &holds = timing.get_timing_result().min_delay_violations;
    ASSERT_EQ(holds.size(), 1);
    EXPECT_EQ(holds[0].segments.front().type, CriticalPath::Segment::Type::CLK_TO_CLK);
    EXPECT_EQ(holds[0].segments.front().delay, 5000);
    timing.set_route_delay(CellPortKey(launch->name, id_CLK), DelayPair(500, 700));
    timing.run(false, false, false, true);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(output->name, id_I)),
              5000 - info.clockToQ.maxDelay() - 2000 - 700);
    EXPECT_EQ(timing.get_worst_setup_slack(), 5000 - info.clockToQ.maxDelay() - 2000 - 700);
}

TEST_F(IoDelayTest, WorstSetupSlackDoesNotScalePhaseRelatedIoMarginByFmax)
{
    auto *shifted = net("shifted");
    shifted->clkconstr = std::make_unique<ClockConstraint>(*clock->clkconstr);
    clock->clkconstr->phase_group = shifted->clkconstr->phase_group = ctx->id("pll");
    shifted->clkconstr->phase_shift = 5000;
    sdc("set_output_delay -clock shifted -min 0 [get_ports dout]\n"
        "set_output_delay -clock shifted -max 4.5 [get_ports dout]\n");
    TimingAnalyser timing(ctx.get()); timing.with_clock_skew = true; timing.setup(false, false, true);
    const auto margin = 5000 - ctx->getPortClockingInfo(launch, id_Q, 0).clockToQ.maxDelay() - 4500;
    ASSERT_LT(margin, 0);
    EXPECT_EQ(timing.get_worst_setup_slack(), margin);
    const auto &fmax = timing.get_timing_result().clock_fmax.at(clock->name);
    const double reconstructed_ns = 1000.0 / fmax.constraint - 1000.0 / fmax.achieved;
    EXPECT_NEAR(reconstructed_ns, 2 * ctx->getDelayNS(margin), 1e-5);

    sdc("set_false_path -from [get_clocks memory] -to [get_clocks shifted]\n");
    timing.setup(false, false, true);
    EXPECT_EQ(timing.get_worst_setup_slack(), std::numeric_limits<delay_t>::max());
}

TEST_F(IoDelayTest, VirtualClockIsIgnoredAndRegisteredIoFails)
{
    const bool saved_warn = log_warn_as_error;
    log_warn_as_error = false;
    std::stringstream warnings;
    log_streams.emplace_back(&warnings, LogLevel::WARNING_MSG);
    EXPECT_NO_THROW(sdc("create_clock -period 10 -name virtual\n"));
    EXPECT_NO_THROW(sdc("create_clock -period 12\n"));
    log_streams.pop_back();
    log_warn_as_error = saved_warn;
    EXPECT_NE(warnings.str().find("Ignoring virtual create_clock 'virtual'"), std::string::npos) << warnings.str();
    EXPECT_NE(warnings.str().find("Ignoring virtual create_clock with no physical target"), std::string::npos)
            << warnings.str();
    EXPECT_EQ(ctx->sdc_clock_names.count("virtual"), 0u);
    EXPECT_EQ(ctx->settings.count(ctx->id("sdc/clock/virtual")), 0u);
    EXPECT_THROW(sdc("create_clock -period 0 -name virtual\n"), log_execution_error_exception);
    EXPECT_EQ(clock->clkconstr->period.minDelay(), ctx->getDelayFromNS(10));
    sdc("set_output_delay -clock memory 2 [get_ports dout]\n");
    output->type = id_MISTRAL_SDROUT;
    output->addInput(id_CLK); output->connectPort(id_CLK, clock);
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, EmptyClockTargetExpressionIsAnError)
{
    const auto period = clock->clkconstr->period.minDelay();
    std::stringstream errors;
    log_streams.emplace_back(&errors, LogLevel::ERROR_MSG);
    EXPECT_THROW(sdc("create_clock -period 5 -name typo [get_ports clkk]\n"), log_execution_error_exception);
    EXPECT_THROW(sdc("create_clock -period 5 [get_nets missing_clock]\n"), log_execution_error_exception);
    EXPECT_THROW(sdc("create_clock -period 5 [get_pins capture/NO_SUCH]\n"), log_execution_error_exception);
    EXPECT_THROW(sdc("create_clock -period 5 [get_cells missing_cell]\n"), log_execution_error_exception);
    log_streams.pop_back();
    int unmatched = 0;
    for (size_t pos = 0; (pos = errors.str().find("create_clock target matched no objects", pos)) != std::string::npos;
         pos += 1)
        ++unmatched;
    EXPECT_EQ(unmatched, 4) << errors.str();
    EXPECT_EQ(errors.str().find("Ignoring virtual create_clock"), std::string::npos) << errors.str();
    EXPECT_EQ(ctx->sdc_clock_names.count("typo"), 0u);
    EXPECT_EQ(ctx->settings.count(ctx->id("sdc/clock/typo")), 0u);
    ASSERT_EQ(ctx->sdc_clock_names.count("memory"), 1u);
    EXPECT_EQ(ctx->sdc_clock_names.at("memory"), clock->name);
    EXPECT_EQ(clock->clkconstr->period.minDelay(), period);

    EXPECT_NO_THROW(sdc("create_clock -period 8 -name data [get_ports din]\n"));
    EXPECT_EQ(ctx->sdc_clock_names.at("data"), input->getPort(id_PAD)->name);
    EXPECT_EQ(input->getPort(id_PAD)->clkconstr->period.minDelay(), ctx->getDelayFromNS(8));
    EXPECT_EQ(clock->clkconstr->period.minDelay(), period);
}

TEST_F(IoDelayTest, ClockFalsePathCutsExternalSetupAndHold)
{
    sdc("set_output_delay -clock [get_clocks memory] -min -2 [get_ports dout]\n"
        "set_output_delay -clock memory -max 40 [get_ports dout]\n"
        "set_false_path -from [get_clocks memory] -to [get_clocks memory]\n");
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    const auto &result = timing.get_timing_result();
    EXPECT_TRUE(result.clock_paths.empty());
    EXPECT_TRUE(result.min_delay_violations.empty());
    EXPECT_TRUE(result.clock_setup_slack.empty());
}

TEST_F(IoDelayTest, SetupMulticycleRelaxesExternalSetupWithoutRelaxingHold)
{
    sdc("set_output_delay -clock memory -min -2 [get_ports dout]\n"
        "set_output_delay -clock memory -max 4 [get_ports dout]\n"
        "set_multicycle_path -setup 2 -from [get_clocks memory] -to [get_clocks memory]\n");
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    auto info = ctx->getPortClockingInfo(launch, id_Q, 0);
    EXPECT_EQ(timing.get_setup_slack(CellPortKey(output->name, id_I)), 20000 - info.clockToQ.maxDelay() - 4000);
    const auto &holds = timing.get_timing_result().min_delay_violations;
    ASSERT_EQ(holds.size(), 1);
    EXPECT_EQ(holds[0].segments.back().delay, -2000);
}

TEST_F(IoDelayTest, RegisteredDdrFabricHandoffUsesRisingEdgeForBothWords)
{
    bidir->type = id_MISTRAL_SDRIO;
    bidir->params[ctx->id("IOREG_IN")] = 1;
    bidir->disconnectPort(id_O);
    bidir->ports.erase(id_O);
    bidir->addInput(id_CLKIN);
    bidir->connectPort(id_CLKIN, clock);
    bidir->addOutput(id_Q_H);
    bidir->addOutput(id_Q_L);
    auto *high_data = input->getPort(id_O);
    input->disconnectPort(id_O);
    bidir->connectPort(id_Q_H, high_data);
    auto *low_capture = ff("low_capture");
    bidir->connectPort(id_Q_L, net("low_data"));
    low_capture->connectPort(id_DATAIN, bidir->getPort(id_Q_L));
    ctx->assignArchInfo();
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    for (auto *sink : {capture, low_capture}) {
        auto reports = timing.get_report_setup_paths(16);
        for (const auto &entry : timing.get_timing_result().clock_paths) reports.push_back(entry.second);
        auto found = std::find_if(reports.begin(), reports.end(), [&](const CriticalPath &path) {
            return !path.segments.empty() && path.segments.back().to.first == sink->name;
        });
        ASSERT_NE(found, reports.end());
        const auto &path = *found;
        EXPECT_EQ(path.clock_pair.start.clock, clock->name);
        EXPECT_EQ(path.clock_pair.start.edge, RISING_EDGE);
        EXPECT_EQ(path.max_delay, 10000);
        EXPECT_GT(timing.get_criticality(CellPortKey(sink->name, id_DATAIN)), 0);
    }
}

TEST_F(IoDelayTest, RegisteredFabricTimingDoesNotEnableExternalPadTiming)
{
    bidir->type = id_MISTRAL_SDRIO;
    bidir->params[ctx->id("IOREG_OUT")] = 1;
    bidir->params[ctx->id("IOREG_OE")] = 1;
    bidir->addInput(id_CLK);
    bidir->connectPort(id_CLK, clock);
    int count = 0;
    EXPECT_EQ(ctx->getPortTimingClass(bidir, id_I, count), TMG_REGISTER_INPUT);
    EXPECT_EQ(count, 1);
    sdc("set_output_delay -clock memory 1 [get_ports {dq[*]}]\n");
    ctx->assignArchInfo();
    TimingAnalyser timing(ctx.get());
    EXPECT_THROW(timing.setup(false, false, true), log_execution_error_exception);
}

TEST_F(IoDelayTest, UncharacterizedElectricalProfilesKeepRegisterTimingUnsupported)
{
    bidir->type = id_MISTRAL_SDRIO;
    bidir->params[ctx->id("IOREG_IN")] = 1;
    bidir->addOutput(id_Q_H);
    int count = 0;
    EXPECT_EQ(ctx->getPortTimingClass(bidir, id_Q_H, count), TMG_REGISTER_OUTPUT);
    for (const auto &setting : {std::make_pair("D3_DELAY", "1"),
                                std::make_pair("ENABLE_BUS_HOLD_CIRCUITRY", "ON"),
                                std::make_pair("IO_STANDARD", "3.3-V LVCMOS")}) {
        bidir->attrs[ctx->id(setting.first)] = std::string(setting.second);
        EXPECT_EQ(ctx->getPortTimingClass(bidir, id_Q_H, count), TMG_IGNORE);
        EXPECT_EQ(count, 0);
        bidir->attrs.erase(ctx->id(setting.first));
    }
    output->type = id_MISTRAL_SDROUT;
    output->attrs[ctx->id("D5_DELAY")] = std::string("31");
    EXPECT_EQ(ctx->getPortTimingClass(output, id_I, count), TMG_ENDPOINT);
    EXPECT_EQ(count, 0);
}

TEST_F(IoDelayTest, RegisteredOutputFabricPathIsTimedButExternalPadRemainsUnsupported)
{
    output->type = id_MISTRAL_SDROUT;
    output->addInput(id_CLK);
    output->addInput(id_CEOUT);
    output->connectPort(id_CLK, clock);
    output->connectPort(id_CEOUT, launch->getPort(id_Q));
    ctx->assignArchInfo();
    TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
    auto source = ctx->getPortClockingInfo(launch, id_Q, 0);
    for (auto pin : {id_I, id_CEOUT}) {
        int count = 0;
        EXPECT_EQ(ctx->getPortTimingClass(output, pin, count), TMG_REGISTER_INPUT);
        EXPECT_EQ(count, 1);
        EXPECT_EQ(timing.get_setup_slack(CellPortKey(output->name, pin)),
                  10000 - source.clockToQ.maxDelay() - 120);
        EXPECT_GT(timing.get_criticality(CellPortKey(output->name, pin)), 0);
    }
    auto path = find_path(timing.get_timing_result(), output);
    ASSERT_FALSE(path.segments.empty());
    EXPECT_EQ(path.clock_pair.end.clock, clock->name);
    EXPECT_EQ(path.segments.back().type, CriticalPath::Segment::Type::SETUP);
    EXPECT_EQ(path.segments.back().delay, 120);
    sdc("set_output_delay -clock memory 1 [get_ports dout]\n");
    TimingAnalyser external(ctx.get());
    EXPECT_THROW(external.setup(false, false, true), log_execution_error_exception);
}

TEST_F(IoDelayTest, RegisteredPadReadEdgesAndWriteDataOeAreIndependent)
{
    registered_boundaries();
    TimingAnalyser timing(ctx.get()); timing.setup(true, true, true);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "rise", true)), 6800);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "fall", true)), 700);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "data", false)), 5500);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "oe", false)), 5100);
    auto paths = timing.get_report_setup_paths(16);
    for (const auto &entry : timing.get_timing_result().clock_paths) paths.push_back(entry.second);
    bool rising = false, falling = false;
    int write_setups = 0;
    for (const auto &path : paths) {
        auto end = path.segments.back().to.second;
        if (end == boundary_key("write", "data", false).port || end == boundary_key("write", "oe", false).port) {
            ++write_setups;
            EXPECT_EQ(path.segments.front().type, CriticalPath::Segment::Type::CLK_TO_Q);
            EXPECT_EQ(path.segments.back().delay, 4000);
            EXPECT_EQ(path.segments.size(), 2);
        }
        if (path.segments.back().to != std::make_pair(bidir->name, boundary_key("read", "rise", true).port) &&
            path.segments.back().to != std::make_pair(bidir->name, boundary_key("read", "fall", true).port)) continue;
        EXPECT_EQ(path.segments.front().type, CriticalPath::Segment::Type::SOURCE);
        EXPECT_EQ(path.segments.front().delay, 3000);
        EXPECT_EQ(path.segments.back().type, CriticalPath::Segment::Type::SETUP);
        EXPECT_EQ(path.segments.size(), 2);
        if (path.clock_pair.end.edge == RISING_EDGE) { rising = true; EXPECT_EQ(path.max_delay, 10000); }
        else { falling = true; EXPECT_EQ(path.max_delay, 4000); }
    }
    EXPECT_TRUE(rising); EXPECT_TRUE(falling);
    EXPECT_EQ(write_setups, 2);
    int writes = 0;
    for (const auto &path : timing.get_timing_result().min_delay_violations) {
        auto end = path.segments.back().to.second;
        if (end != boundary_key("write", "data", false).port && end != boundary_key("write", "oe", false).port) continue;
        ++writes;
        auto launch = std::find_if(path.segments.begin(), path.segments.end(), [](const CriticalPath::Segment &seg) {
            return seg.type == CriticalPath::Segment::Type::CLK_TO_Q;
        });
        ASSERT_NE(launch, path.segments.end());
        EXPECT_EQ(launch->delay, end == boundary_key("write", "data", false).port ? 100 : 300);
        EXPECT_EQ(path.segments.back().type, CriticalPath::Segment::Type::HOLD);
        delay_t total = 0; for (const auto &seg : path.segments) total += seg.delay;
        EXPECT_EQ(total, end == boundary_key("write", "data", false).port ? -900 : -700);
    }
    EXPECT_EQ(writes, 2);
}

TEST_F(IoDelayTest, RegisteredPadClockSkewAndMulticycleUseTheSameReportFrame)
{
    registered_boundaries();
    TimingAnalyser timing(ctx.get()); timing.with_clock_skew = true; timing.setup(false, false, true);
    timing.set_route_delay(CellPortKey(bidir->name, id_CLKIN), DelayPair(400, 700));
    timing.set_route_delay(CellPortKey(bidir->name, id_CLK), DelayPair(200, 500));
    timing.run(false, false, false, true);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "rise", true)), 7200);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "fall", true)), 1100);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "data", false)), 5000);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "oe", false)), 4600);
    auto paths = timing.get_report_setup_paths(16);
    for (const auto &entry : timing.get_timing_result().clock_paths) paths.push_back(entry.second);
    for (const auto &path : paths) {
        auto port = path.segments.back().to.second;
        if (path.segments.back().to.first != bidir->name || port.str(ctx.get()).find("$timing$") == std::string::npos) continue;
        delay_t total = 0; for (const auto &seg : path.segments) total += seg.delay;
        EXPECT_EQ(path.max_delay - total, timing.get_setup_slack(CellPortKey(bidir->name, port)));
    }
    auto hold = timing.get_timing_result().clock_hold_slack.at(clock->name);
    sdc("set_multicycle_path -setup 2 -from [get_clocks memory] -to [get_clocks memory]\n");
    timing.setup(false, false, true);
    timing.set_route_delay(CellPortKey(bidir->name, id_CLKIN), DelayPair(400, 700));
    timing.set_route_delay(CellPortKey(bidir->name, id_CLK), DelayPair(200, 500));
    timing.run(false, false, false, true);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "fall", true)), 11100);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "oe", false)), 14600);
    EXPECT_EQ(timing.get_timing_result().clock_hold_slack.at(clock->name), hold);
}

TEST_F(IoDelayTest, RegisteredPadGraphDoesNotChangeCheckpointOrLeakAcrossSetup)
{
    struct Diagnostics {
        std::ostringstream stream;
        Diagnostics() { log_streams.emplace_back(&stream, LogLevel::INFO_MSG); }
        ~Diagnostics() { log_streams.pop_back(); }
    } diagnostics;
    registered_boundaries();
    ctx->settings[ctx->id("synth")] = 1;
    std::ostringstream before, after; std::string filename = "boundary.json";
    ASSERT_TRUE(write_json_file(before, filename, ctx.get()));
    auto users = bidir->getPort(id_PAD)->users.entries();
    auto nets = ctx->nets.size(), cells = ctx->cells.size(), pins = bidir->ports.size();
    TimingAnalyser timing(ctx.get()); timing.setup(true, true, true);
    timing.setup(true, true, true);
    ASSERT_TRUE(write_json_file(after, filename, ctx.get()));
    EXPECT_EQ(before.str(), after.str());
    EXPECT_EQ(ctx->nets.size(), nets); EXPECT_EQ(ctx->cells.size(), cells); EXPECT_EQ(bidir->ports.size(), pins);
    EXPECT_EQ(bidir->getPort(id_PAD)->users.entries(), users);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "fall", true)), 700);
    std::vector<EndpointClockPairTiming> rows;
    EXPECT_FALSE(timing.get_endpoint_clock_pair_timings(boundary_key("read", "fall", true), rows));
    ArchArgs args; args.device = "5CSEBA6U23I7";
    auto fresh = std::make_unique<IoBoundaryTestContext>(args);
    fresh->createNet(fresh->id("$PACKER_GND_NET")); fresh->createNet(fresh->id("$PACKER_VCC_NET"));
    std::istringstream incoming(before.str());
    ASSERT_TRUE(parse_json(incoming, filename, fresh.get()));
    const auto &models = static_cast<IoBoundaryTestContext *>(ctx.get())->boundary_models;
    for (const auto &entry : models) {
        auto key = std::make_pair(fresh->id(entry.first.first.str(ctx.get())), entry.first.second);
        for (auto model : entry.second) {
            model.name = fresh->id(model.name.str(ctx.get()));
            model.clocking.clock_port = fresh->id(model.clocking.clock_port.str(ctx.get()));
            fresh->boundary_models[key].push_back(model);
        }
    }
    fresh->assignArchInfo();
    TimingAnalyser restored(fresh.get()); ASSERT_NO_THROW(restored.setup(true, true, true)) << diagnostics.stream.str();
    EXPECT_EQ(restored.get_setup_slack(CellPortKey(fresh->id(bidir->name.str(ctx.get())),
                  fresh->id("PAD$timing$read$fall$register"))), 700);
    // Reports may name aliases, but must not look them up as routed pins or
    // assume an external input pad net has a physical design driver.
    for (const auto &entry : ctx->cells) {
        auto *cell = entry.second.get();
        for (auto bel : ctx->getBels()) {
            if (ctx->getBoundBelCell(bel) || !ctx->isValidBelForCellType(cell->type, bel)) continue;
            ctx->bindBel(bel, cell, STRENGTH_USER);
            break;
        }
        ASSERT_NE(cell->bel, BelId());
    }
    ctx->timing_result = timing.get_timing_result();
    ctx->timing_result.report_setup_paths = timing.get_report_setup_paths(16);
    ctx->detailed_timing_report = true;
    std::ostringstream report; ASSERT_NO_THROW(ctx->writeJsonReport(report));
    std::string error;
    auto json = json11::Json::parse(report.str(), error);
    ASSERT_TRUE(error.empty()) << error;
    bool found_pad = false;
    for (const auto &row : json["detailed_net_timings"].array_items()) {
        if (row["net"].string_value() != bidir->getPort(id_PAD)->name.str(ctx.get())) continue;
        found_pad = true;
        EXPECT_TRUE(row["driver"].is_null());
        for (const auto &sink : row["endpoints"].array_items()) {
            EXPECT_EQ(sink["source"]["cell"].string_value(), bidir->name.str(ctx.get()));
            EXPECT_NE(sink["source"]["port"].string_value().find("$timing$"), std::string::npos);
            EXPECT_TRUE(sink["setup_checked"].bool_value());
            EXPECT_TRUE(sink["hold_checked"].bool_value());
            EXPECT_TRUE(sink["setup_slack_ns"].is_number());
            EXPECT_TRUE(sink["hold_slack_ns"].is_number());
        }
    }
    EXPECT_TRUE(found_pad);
}

TEST_F(IoDelayTest, DetailedPadCoverageDistinguishesSetupOnly)
{
    registered_boundaries();
    TimingAnalyser timing(ctx.get());
    timing.setup_only = true;
    timing.setup(true, false, true);
    int checked = 0;
    for (const auto &net : timing.get_timing_result().detailed_net_timings) {
        for (const auto &sink : net.second) {
            if (sink.cell_port.first != bidir->name ||
                sink.cell_port.second.str(ctx.get()).find("PAD$timing$") != 0) continue;
            ++checked;
            EXPECT_TRUE(sink.setup_checked);
            EXPECT_FALSE(sink.hold_checked);
            EXPECT_EQ(sink.setup_slack, timing.get_setup_slack(CellPortKey(sink.cell_port.first, sink.cell_port.second)));
        }
    }
    EXPECT_EQ(checked, 4); // two capture edges, data and OE
}

TEST_F(IoDelayTest, RegisteredPadCutsDoNotBypassModelAndClockValidation)
{
    registered_boundaries();
    sdc("set_false_path -from [get_clocks memory] -to [get_clocks memory]\n");
    TimingAnalyser cut(ctx.get()); cut.setup(true, false, true);
    EXPECT_EQ(cut.get_criticality(boundary_key("read", "fall", true)), 0);
    EXPECT_EQ(cut.get_criticality(boundary_key("write", "oe", false)), 0);
    EXPECT_TRUE(cut.get_timing_result().clock_setup_slack.empty());
    EXPECT_TRUE(cut.get_timing_result().min_delay_violations.empty());
    // An arrival can still be reported after a clock cut. It must never be
    // mistaken for a setup/hold check by coverage consumers.
    bool found_cut = false;
    for (const auto &net : cut.get_timing_result().detailed_net_timings) {
        for (const auto &sink : net.second) {
            if (sink.cell_port.first != bidir->name) continue;
            found_cut = true;
            EXPECT_FALSE(sink.setup_checked);
            EXPECT_FALSE(sink.hold_checked);
        }
    }
    EXPECT_TRUE(found_cut);
    auto &models = static_cast<IoBoundaryTestContext *>(ctx.get())->boundary_models;
    auto saved = models[{bidir->name, true}];
    models[{bidir->name, true}].front().clocking.clock_port = id_ACLR;
    TimingAnalyser invalid(ctx.get());
    EXPECT_THROW(invalid.setup(), log_execution_error_exception);
    models[{bidir->name, true}] = saved;
    models[{bidir->name, true}].front().clocking.clock_port = id_I;
    TimingAnalyser not_clock(ctx.get());
    EXPECT_THROW(not_clock.setup(), log_execution_error_exception);
    models[{bidir->name, true}] = saved;
    models[{bidir->name, true}].front().clocking.setup = DelayPair(300, 200);
    TimingAnalyser reversed(ctx.get());
    EXPECT_THROW(reversed.setup(), log_execution_error_exception);
    models[{bidir->name, true}] = saved;
    models[{bidir->name, true}].push_back(saved.front());
    TimingAnalyser overlap(ctx.get());
    EXPECT_THROW(overlap.setup(), log_execution_error_exception);
    models[{bidir->name, true}] = saved;
    auto *unrelated = net("unrelated"); ctx->addClock(unrelated->name, 125);
    auto write_saved = models[{bidir->name, false}];
    models[{bidir->name, false}].front().clocking.clockToQ = DelayQuad(100, 500, 300, 200);
    TimingAnalyser invalid_output(ctx.get());
    EXPECT_THROW(invalid_output.setup(), log_execution_error_exception);
    models[{bidir->name, false}] = write_saved;
    bidir->disconnectPort(id_CLKIN); bidir->connectPort(id_CLKIN, unrelated);
    TimingAnalyser mismatched(ctx.get());
    EXPECT_THROW(mismatched.setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, RegisteredPadUsesSeparatePhaseRelatedCaptureClock)
{
    registered_boundaries();
    auto *shifted = net("shifted_capture");
    shifted->clkconstr = std::make_unique<ClockConstraint>(*clock->clkconstr);
    clock->clkconstr->phase_group = shifted->clkconstr->phase_group = ctx->id("memory_pll");
    shifted->clkconstr->phase_shift = 3000;
    bidir->disconnectPort(id_CLKIN); bidir->connectPort(id_CLKIN, shifted);
    TimingAnalyser timing(ctx.get()); timing.with_clock_skew = true; timing.setup(false, false, true);
    timing.set_route_delay(CellPortKey(bidir->name, id_CLKIN), DelayPair(400, 700));
    timing.run(false, false, false, true);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "rise", true)), 200);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "fall", true)), 4100);
    auto paths = timing.get_report_setup_paths(16);
    for (const auto &entry : timing.get_timing_result().clock_paths) paths.push_back(entry.second);
    for (const auto &path : timing.get_timing_result().xclock_paths) paths.push_back(path);
    bool found = false;
    for (const auto &path : paths) {
        if (path.segments.back().to.second != boundary_key("read", "rise", true).port) continue;
        found = true;
        EXPECT_EQ(path.clock_pair.end.clock, shifted->name);
        EXPECT_EQ(path.max_delay, 3000);
        delay_t total = 0; for (const auto &segment : path.segments) total += segment.delay;
        EXPECT_EQ(path.max_delay - total, 200);
    }
    EXPECT_TRUE(found);
}

TEST_F(IoDelayTest, PrimitiveClockLimitsFollowRoutedWaveformAndReentry)
{
    registered_boundaries();
    auto &models = static_cast<IoBoundaryTestContext *>(ctx.get())->clock_models;
    models[bidir->name] = {{id_CLKIN, 1538, 170, 190}, {id_CLK, 1538, 810, 780}};
    TimingAnalyser timing(ctx.get());
    EXPECT_NO_THROW(timing.setup());
    EXPECT_TRUE(timing.primitive_clock_timings.empty());
    timing.collect_primitive_clock_timings = true;
    // A large constant delay moves both edges without narrowing either pulse.
    timing.set_route_delay(CellPortKey(bidir->name, id_CLK), DelayPair(5000));
    EXPECT_NO_THROW(timing.run(false));
    timing.set_route_delay(CellPortKey(bidir->name, id_CLK), DelayPair(0, 3190));
    EXPECT_NO_THROW(timing.run(false)); // exactly the 810 ps high requirement
    ASSERT_EQ(timing.primitive_clock_timings.size(), 2U);
    bool observed = false;
    for (const auto &row : timing.primitive_clock_timings) {
        if (row.endpoint.port != id_CLK) continue;
        observed = true;
        EXPECT_EQ(row.endpoint.cell, bidir->name);
        EXPECT_EQ(row.requirement.min_high, 810);
        EXPECT_EQ(row.route.maxDelay(), 3190);
        EXPECT_EQ(row.actual_high, 810);
        EXPECT_EQ(row.actual_low, row.low.minDelay() - 3190);
        EXPECT_EQ(row.actual_period, row.period.minDelay());
    }
    EXPECT_TRUE(observed);
    timing.set_route_delay(CellPortKey(bidir->name, id_CLK), DelayPair(0, 3191));
    EXPECT_THROW(timing.run(false), log_execution_error_exception);
    timing.set_route_delay(CellPortKey(bidir->name, id_CLK), DelayPair(0));
    EXPECT_NO_THROW(timing.run(false));
    clock->clkconstr->high = DelayPair(8000);
    clock->clkconstr->low = DelayPair(2000);
    timing.set_route_delay(CellPortKey(bidir->name, id_CLKIN), DelayPair(0, 1811));
    EXPECT_THROW(timing.run(false), log_execution_error_exception); // low capture pulse
    EXPECT_NO_THROW(timing.setup()); // no stale route bounds after setup
    models.clear();
    EXPECT_NO_THROW(timing.setup()); // no cached primitive checks either
    EXPECT_TRUE(timing.primitive_clock_timings.empty());
}

TEST_F(IoDelayTest, PrimitiveClockLimitsCannotBeCutOrRelaxed)
{
    registered_boundaries();
    static_cast<IoBoundaryTestContext *>(ctx.get())->clock_models[bidir->name] = {{id_CLKIN, 1538, 170, 190}};
    sdc("set_false_path -from [get_clocks memory] -to [get_clocks memory]\n");
    TimingAnalyser timing(ctx.get());
    timing.with_clock_skew = false;
    timing.setup_only = true;
    clock->clkconstr->period = DelayPair(1537);
    clock->clkconstr->high = DelayPair(770);
    clock->clkconstr->low = DelayPair(767);
    EXPECT_THROW(timing.setup(), log_execution_error_exception);
    clock->clkconstr->period = DelayPair(1538);
    clock->clkconstr->low = DelayPair(768);
    EXPECT_NO_THROW(timing.setup());
    // setup restores persisted explicit clocks; use a genuinely unconstrained net.
    bidir->disconnectPort(id_CLKIN);
    bidir->connectPort(id_CLKIN, net("unconstrained-clock"));
    EXPECT_THROW(timing.setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, PrimitiveClockModelsRejectMalformedDeclarations)
{
    registered_boundaries();
    auto &models = static_cast<IoBoundaryTestContext *>(ctx.get())->clock_models;
    models[bidir->name] = {{id_CLKIN, -1, 170, 190}};
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    models[bidir->name] = {{id_I, 1538, 170, 190}};
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    models[bidir->name] = {{id_CLKIN, 1538, 170, 190}, {id_CLKIN, 1538, 170, 190}};
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    models[bidir->name] = {{id_CLKIN, 1538, 170, 190}};
    clock->clkconstr->high = DelayPair(5000, 4000);
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, NativeReferencePadModelsTimeCompleteDqAndGuardClock)
{
    registered_boundaries();
    auto *native = static_cast<IoBoundaryTestContext *>(ctx.get());
    native->native_models = true;
    bidir->params[ctx->id("IOREG_IN_DDR")] = 1;
    bidir->attrs[id_LOC] = std::string("PIN_V12");
    bidir->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("30P");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("V12")), bidir, STRENGTH_LOCKED);
    ASSERT_EQ(ctx->getRegisteredIoTiming(bidir, id_PAD, true).size(), 2u);
    ASSERT_EQ(ctx->getRegisteredIoTiming(bidir, id_PAD, false).size(), 2u);
    TimingAnalyser timing(ctx.get());
    EXPECT_NO_THROW(timing.setup(true, false, true));
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "high", true)), 5090);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "low", true)), -900);
    const auto read = ctx->getRegisteredIoTiming(bidir, id_PAD, true);
    EXPECT_EQ(read[0].clocking.hold.maxDelay(), -310);
    EXPECT_EQ(read[1].clocking.hold.maxDelay(), -300);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "data", false)), 720);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "oe", false)), 580);
    EXPECT_EQ(ctx->getPrimitiveClockRequirements(bidir).size(), 2u);
    clock->clkconstr->high = DelayPair(800);
    clock->clkconstr->low = DelayPair(9200);
    sdc("set_false_path -from [get_clocks memory] -to [get_clocks memory]\n");
    EXPECT_THROW(timing.setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, NativeReferenceProfileRejectsUnqualifiedPinsLoadsAndModes)
{
    registered_boundaries();
    static_cast<IoBoundaryTestContext *>(ctx.get())->native_models = true;
    bidir->params[ctx->id("IOREG_IN_DDR")] = 1;
    bidir->attrs[id_LOC] = std::string("PIN_V12");
    bidir->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("3e-11");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("V12")), bidir, STRENGTH_LOCKED);
    ASSERT_EQ(ctx->getRegisteredIoTiming(bidir, id_PAD, false).size(), 2u);
    for (const char *value : {"31P", "-1P", "nan", "inf", "30Pjunk", "", "30", "1e300", "1e-400", "1e-400P"}) {
        bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string(value);
        EXPECT_TRUE(ctx->getRegisteredIoTiming(bidir, id_PAD, false).empty()) << value;
        // External capacitance does not alter the input-capture envelope.
        EXPECT_EQ(ctx->getRegisteredIoTiming(bidir, id_PAD, true).size(), 2u);
    }
    bidir->attrs.erase(ctx->id("BOARD_MODEL_FAR_C"));
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("30P");
    bidir->params[ctx->id("IOREG_OE")] = 0;
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    bidir->params[ctx->id("IOREG_OE")] = 1;
    bidir->params[ctx->id("IOREG_OUT")] = 0;
    EXPECT_TRUE(ctx->getRegisteredIoTiming(bidir, id_PAD, false).empty());
    bidir->params[ctx->id("IOREG_OUT")] = 1;
    bidir->params[ctx->id("IOREG_IN_DDR")] = 0;
    EXPECT_EQ(ctx->getRegisteredIoTiming(bidir, id_PAD, true).size(), 1u);
    bidir->params[ctx->id("IOREG_IN")] = 0;
    EXPECT_TRUE(ctx->getRegisteredIoTiming(bidir, id_PAD, true).empty());
    bidir->params[ctx->id("IOREG_IN")] = 1;
    bidir->params[ctx->id("IOREG_IN_DDR")] = 1;
    for (const auto &option : std::vector<std::pair<const char *, const char *>>{
            {"CURRENT_STRENGTH_NEW", "8MA"}, {"SLEW_RATE", "0"}, {"WEAK_PULL_UP_RESISTOR", "ON"},
            {"D5_DELAY", "1"}, {"ENABLE_BUS_HOLD_CIRCUITRY", "ON"}, {"IO_STANDARD", "3.3-V LVCMOS"}}) {
        bidir->attrs[ctx->id(option.first)] = std::string(option.second);
        EXPECT_TRUE(ctx->getRegisteredIoTiming(bidir, id_PAD, true).empty()) << option.first;
        EXPECT_TRUE(ctx->getRegisteredIoTiming(bidir, id_PAD, false).empty()) << option.first;
        bidir->attrs.erase(ctx->id(option.first));
    }
    bidir->attrs[id_LOC] = std::string("PIN_E8"); // another tested pin, but not this physical BEL
    EXPECT_TRUE(ctx->getRegisteredIoTiming(bidir, id_PAD, true).empty());
    bidir->attrs[id_LOC] = std::string("PIN_W15"); // not among the qualified DQ pins
    EXPECT_TRUE(ctx->getRegisteredIoTiming(bidir, id_PAD, false).empty());
    bidir->attrs[id_LOC] = std::string("PIN_V12");
    bidir->attrs.erase(ctx->id("NEXTPNR_GPIO_TIMING_PROFILE"));
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, NativeReferenceProfileSupportsStandaloneSdrOutputAndDdrInput)
{
    static_cast<IoBoundaryTestContext *>(ctx.get())->native_models = true;
    output->type = id_MISTRAL_SDROUT;
    output->addInput(id_CLK); output->connectPort(id_CLK, clock);
    output->attrs[id_LOC] = std::string("PIN_Y11");
    output->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    output->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("0");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("Y11")), output, STRENGTH_LOCKED);
    auto write = ctx->getRegisteredIoTiming(output, id_PAD, false);
    ASSERT_EQ(write.size(), 1u);
    EXPECT_EQ(write.front().name, ctx->id("data"));
    EXPECT_EQ(write.front().clocking.clockToQ.maxDelay(), 4150); // declared 0 pF: the unloaded late bound
    EXPECT_EQ(ctx->getPrimitiveClockRequirements(output).size(), 1u);
    input->type = id_MISTRAL_DDRIN;
    input->addInput(id_CLK); input->connectPort(id_CLK, clock);
    input->attrs[id_LOC] = std::string("PIN_V12");
    input->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("V12")), input, STRENGTH_LOCKED);
    auto read = ctx->getRegisteredIoTiming(input, id_PAD, true);
    ASSERT_EQ(read.size(), 2u);
    EXPECT_EQ(read.front().clocking.clock_port, id_CLK);
    EXPECT_EQ(ctx->getPrimitiveClockRequirements(input).size(), 1u);
    input->type = id_MISTRAL_SDRIN;
    EXPECT_EQ(ctx->getRegisteredIoTiming(input, id_PAD, true).size(), 1u);
    output->type = id_MISTRAL_DDROUT;
    EXPECT_TRUE(ctx->getRegisteredIoTiming(output, id_PAD, false).empty());
}

TEST_F(IoDelayTest, NativeClockForwardingPreservesPadPolarityAndBothLaunchPhases)
{
    static_cast<IoBoundaryTestContext *>(ctx.get())->native_models = true;
    output->disconnectPort(id_I); output->ports.erase(id_I);
    output->type = id_MISTRAL_DDROUT;
    output->addInput(id_CLK); output->connectPort(id_CLK, clock);
    output->attrs[id_LOC] = std::string("PIN_AD20");
    output->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    output->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("30P");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("AD20")), output, STRENGTH_LOCKED);
    for (bool normal : {true, false}) {
        output->params[id_DDR_HIGH] = int(normal);
        auto models = ctx->getRegisteredIoTiming(output, id_PAD, false);
        ASSERT_EQ(models.size(), 2u);
        EXPECT_EQ(models[0].name, ctx->id(normal ? "rise" : "fall"));
        EXPECT_EQ(models[0].clocking.edge, RISING_EDGE);
        EXPECT_EQ(models[1].name, ctx->id(normal ? "fall" : "rise"));
        EXPECT_EQ(models[1].clocking.edge, FALLING_EDGE);
        sdc("set_output_delay -clock memory -min 0 [get_ports dout]\n"
            "set_output_delay -clock memory -max 1 [get_ports dout]\n");
        TimingAnalyser timing(ctx.get()); timing.setup(true, false, true);
        for (const auto &model : models) {
            const auto key = CellPortKey(output->name, ctx->id(std::string("PAD$timing$write$") +
                                                             model.name.str(ctx.get()) + "$external"));
            const int window = model.clocking.edge == RISING_EDGE ? 10000 : 5000;
            EXPECT_EQ(timing.get_setup_slack(key), window - model.clocking.clockToQ.maxDelay() - 1000);
        }
        EXPECT_EQ(ctx->getPrimitiveClockRequirements(output).size(), 1u);
    }
    output->addInput(id_D_H); output->connectPort(id_D_H, launch->getPort(id_Q));
    EXPECT_TRUE(ctx->getRegisteredIoTiming(output, id_PAD, false).empty());
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
    output->disconnectPort(id_D_H); output->ports.erase(id_D_H);
    output->params.erase(id_DDR_HIGH);
    EXPECT_TRUE(ctx->getRegisteredIoTiming(output, id_PAD, false).empty());
}

TEST_F(IoDelayTest, NativeClockForwardingReferenceAuditCoversEarlyAndLateBounds)
{
    static_cast<IoBoundaryTestContext *>(ctx.get())->native_models = true;
    output->disconnectPort(id_I); output->ports.erase(id_I);
    output->type = id_MISTRAL_DDROUT;
    output->addInput(id_CLK); output->connectPort(id_CLK, clock);
    output->attrs[id_LOC] = std::string("PIN_AD20");
    output->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    output->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("30P");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("AD20")), output, STRENGTH_LOCKED);

    auto load_reference = [](const char *filename) {
        const auto path = std::filesystem::path(__FILE__).parent_path() / "gpio-timing" / filename;
        std::ifstream stream(path);
        EXPECT_TRUE(stream.good()) << path;
        std::stringstream buffer;
        buffer << stream.rdbuf();
        std::string error;
        auto parsed = json11::Json::parse(buffer.str(), error);
        EXPECT_TRUE(error.empty()) << error;
        return parsed;
    };

    auto audit_reference = [](const json11::Json &ref, const std::vector<RegisteredIoTiming> &models,
                              bool check_late) -> std::string {
        const auto &bounds = ref["bounds"];
        if (!bounds.is_object())
            return "missing bounds object";
        if (models.size() != 2u)
            return "expected two launch phases";
        for (const auto &model : models) {
            const bool rising = model.clocking.edge == RISING_EDGE;
            const std::string early_key = rising ? "write_ddr_high_early" : "write_ddr_low_early";
            const std::string late_key = rising ? "write_ddr_high_late" : "write_ddr_low_late";
            const std::string want_edge = rising ? "R" : "F";
            const auto &early = bounds[early_key]["minimum"];
            if (!early.is_object() || !early["value_ps"].is_number() ||
                early["clock_edge"].string_value() != want_edge)
                return "missing or invalid early bound for " + early_key;
            const double early_min_ps = early["value_ps"].number_value();
            if (model.clocking.clockToQ.minDelay() <= 0 ||
                double(model.clocking.clockToQ.minDelay()) > early_min_ps)
                return "early bound exceeds reference minimum for " + early_key;
            if (check_late) {
                const auto &late = bounds[late_key]["maximum"];
                if (!late.is_object() || !late["value_ps"].is_number() ||
                    late["clock_edge"].string_value() != want_edge)
                    return "missing or invalid late bound for " + late_key;
                const double late_max_ps = late["value_ps"].number_value();
                if (double(model.clocking.clockToQ.maxDelay()) < late_max_ps)
                    return "late bound below reference maximum for " + late_key;
            }
        }
        return {};
    };

    const auto ref30 = load_reference("clock-forward-reference30.json");
    const auto ref0 = load_reference("ramtest-pad-reference0.json");
    const auto forward0 = load_reference("clock-forward-reference0.json");

    for (bool normal : {true, false}) {
        output->params[id_DDR_HIGH] = int(normal);
        // A declared 0 pF takes the unloaded late bounds; any other load in
        // (0, 30] pF, however small, takes the 30 pF ones.
        for (const char *load : {"0", "1e-15", "30P"}) {
            const bool unloaded = std::string(load) == "0";
            output->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string(load);
            const auto models = ctx->getRegisteredIoTiming(output, id_PAD, false);
            ASSERT_EQ(models.size(), 2u);
            EXPECT_EQ(models[0].clocking.clockToQ.minDelay(), 1840);
            EXPECT_EQ(models[0].clocking.clockToQ.maxDelay(), unloaded ? 4170 : 5400);
            EXPECT_EQ(models[1].clocking.clockToQ.minDelay(), 1840);
            EXPECT_EQ(models[1].clocking.clockToQ.maxDelay(), unloaded ? 4160 : 5380);
            EXPECT_EQ(audit_reference(ref30, models, !unloaded), "");
            EXPECT_EQ(audit_reference(ref0, models, true), "");
            EXPECT_EQ(audit_reference(forward0, models, true), "");
            // Confirm at least 200 ps guardband below the 0 pF fast-corner minima.
            EXPECT_LE(models[0].clocking.clockToQ.minDelay() + 200,
                      int(ref0["bounds"]["write_ddr_high_early"]["minimum"]["value_ps"].number_value()));
            EXPECT_LE(models[1].clocking.clockToQ.minDelay() + 200,
                      int(ref0["bounds"]["write_ddr_low_early"]["minimum"]["value_ps"].number_value()));
        }
        // Hold checks in STA must observe the nonzero early bound (1840 ps) on both phases, not 0.
        const auto models = ctx->getRegisteredIoTiming(output, id_PAD, false);
        auto check_hold = [&](const char *min_ns, delay_t expected_rise_hold, delay_t expected_fall_hold) {
            sdc(std::string("set_output_delay -clock memory -min ") + min_ns + " [get_ports dout]\n"
                "set_output_delay -clock memory -max 1.0 [get_ports dout]\n");
            TimingAnalyser timing(ctx.get()); timing.setup(false, false, true);
            EXPECT_EQ(timing.get_timing_result().clock_hold_slack.at(clock->name), expected_rise_hold);

            // Positive holds are omitted from min_delay_violations. Move the
            // minimum constraint far enough to report both registered-IO
            // endpoints, then restore that known constraint shift below.
            const char *probe_min_ns = "-7.0";
            const delay_t restore_margin = ctx->getDelayFromNS(std::stof(min_ns) - std::stof(probe_min_ns));
            sdc(std::string("set_output_delay -clock memory -min ") + probe_min_ns + " [get_ports dout]\n"
                "set_output_delay -clock memory -max 1.0 [get_ports dout]\n");
            TimingAnalyser hold_paths(ctx.get()); hold_paths.setup(false, false, true);
            for (const auto &model : models) {
                const auto key = CellPortKey(output->name, ctx->id(std::string("PAD$timing$write$") +
                                                                   model.name.str(ctx.get()) + "$external"));
                const auto &paths = hold_paths.get_timing_result().min_delay_violations;
                auto path = std::find_if(paths.begin(), paths.end(), [&](const CriticalPath &candidate) {
                    return candidate.clock_pair.start.edge == model.clocking.edge && !candidate.segments.empty() &&
                           candidate.segments.back().to == std::make_pair(key.cell, key.port);
                });
                ASSERT_NE(path, paths.end());
                ASSERT_EQ(path->segments.back().type, CriticalPath::Segment::Type::HOLD);
                delay_t reported_hold = 0;
                for (const auto &segment : path->segments)
                    reported_hold += segment.delay;
                EXPECT_EQ(reported_hold + restore_margin,
                          model.clocking.edge == RISING_EDGE ? expected_rise_hold : expected_fall_hold);
            }
        };
        check_hold("-1.5", 340, 5340);
        check_hold("-2.0", -160, 4840);
    }

    // Negative cases: modified references violating early/late bounds or edge metadata must reject.
    output->params[id_DDR_HIGH] = 0;
    const auto models = ctx->getRegisteredIoTiming(output, id_PAD, false);
    auto mutate_bound = [&](const json11::Json &base, const char *key, const char *extremum,
                            const char *field, const json11::Json &value) {
        auto root = base.object_items();
        auto bounds = root["bounds"].object_items();
        auto entry = bounds[key].object_items();
        auto ext = entry[extremum].object_items();
        ext[field] = value;
        entry[extremum] = ext;
        bounds[key] = entry;
        root["bounds"] = bounds;
        return json11::Json(root);
    };
    EXPECT_FALSE(audit_reference(mutate_bound(ref30, "write_ddr_high_early", "minimum", "value_ps", 1839.0),
                                 models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(ref30, "write_ddr_low_early", "minimum", "value_ps", 1839.0),
                                 models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(ref30, "write_ddr_high_late", "maximum", "value_ps", 5401.0),
                                 models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(ref30, "write_ddr_low_late", "maximum", "value_ps", 5381.0),
                                 models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(ref30, "write_ddr_high_early", "minimum", "clock_edge", "F"),
                                 models, true).empty());
    output->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("0");
    const auto unloaded_models = ctx->getRegisteredIoTiming(output, id_PAD, false);
    EXPECT_FALSE(audit_reference(mutate_bound(ref0, "write_ddr_high_late", "maximum", "value_ps", 4171.0),
                                 unloaded_models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(ref0, "write_ddr_low_late", "maximum", "value_ps", 4161.0),
                                 unloaded_models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(ref0, "write_ddr_low_late", "maximum", "clock_edge", "R"),
                                 unloaded_models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(forward0, "write_ddr_high_late", "maximum", "value_ps", 4171.0),
                                 unloaded_models, true).empty());
    EXPECT_FALSE(audit_reference(mutate_bound(forward0, "write_ddr_low_late", "maximum", "value_ps", 4161.0),
                                 unloaded_models, true).empty());
    // The 30 pF reference must reject the unloaded late bounds.
    EXPECT_FALSE(audit_reference(ref30, unloaded_models, true).empty());
    auto missing_early = ref30.object_items();
    auto missing_bounds = missing_early["bounds"].object_items();
    missing_bounds.erase("write_ddr_low_early");
    missing_early["bounds"] = missing_bounds;
    EXPECT_FALSE(audit_reference(json11::Json(missing_early), models, true).empty());
}

TEST_F(IoDelayTest, NativeRegisteredOutputEarlyBoundsCoverReferencesAndReachHold)
{
    registered_boundaries();
    auto *test_ctx = static_cast<IoBoundaryTestContext *>(ctx.get());
    test_ctx->native_models = true;
    bidir->attrs[id_LOC] = std::string("PIN_V12");
    bidir->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("V12")), bidir, STRENGTH_LOCKED);

    auto load_reference = [](const char *filename) {
        const auto path = std::filesystem::path(__FILE__).parent_path() / "gpio-timing" / filename;
        std::ifstream stream(path);
        EXPECT_TRUE(stream.good()) << path;
        std::stringstream buffer;
        buffer << stream.rdbuf();
        std::string error;
        auto parsed = json11::Json::parse(buffer.str(), error);
        EXPECT_TRUE(error.empty()) << error;
        return parsed;
    };
    // Early bounds must sit at least 10% below every 0 pF and 30 pF
    // fast-corner minimum; late bounds at or above every slow-corner maximum.
    auto audit = [&](const json11::Json &ref, const std::vector<RegisteredIoTiming> &models,
                     bool check_late) -> std::string {
        const auto &bounds = ref["bounds"];
        if (!bounds.is_object()) return "missing bounds object";
        for (const auto &model : models) {
            const std::string channel = model.name == ctx->id("oe") ? "oe" : "data";
            const auto &early = bounds["write_" + channel + "_early"]["minimum"];
            if (!early.is_object() || !early["value_ps"].is_number() || early["clock_edge"].string_value() != "R")
                return "missing or invalid early bound for " + channel;
            const double minimum = early["value_ps"].number_value();
            if (model.clocking.clockToQ.minDelay() <= 0 || double(model.clocking.clockToQ.minDelay()) > 0.9 * minimum)
                return "early bound not 10% below the reference minimum for " + channel;
            if (check_late) {
                const auto &late = bounds["write_" + channel + "_late"]["maximum"];
                if (!late.is_object() || !late["value_ps"].is_number())
                    return "missing or invalid late bound for " + channel;
                if (double(model.clocking.clockToQ.maxDelay()) < late["value_ps"].number_value())
                    return "late bound below reference maximum for " + channel;
            }
        }
        return {};
    };
    const auto ref30 = load_reference("ramtest-pad-reference30.json");
    const auto ref0 = load_reference("ramtest-pad-reference0.json");
    for (const char *load : {"0", "1e-15", "30P"}) {
        const bool unloaded = std::string(load) == "0";
        bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string(load);
        const auto models = ctx->getRegisteredIoTiming(bidir, id_PAD, false);
        ASSERT_EQ(models.size(), 2u);
        EXPECT_EQ(models[0].name, ctx->id("data"));
        EXPECT_EQ(models[0].clocking.clockToQ.minDelay(), 1780);
        EXPECT_EQ(models[0].clocking.clockToQ.maxDelay(), unloaded ? 4150 : 5280);
        EXPECT_EQ(models[1].name, ctx->id("oe"));
        EXPECT_EQ(models[1].clocking.clockToQ.minDelay(), 1840);
        EXPECT_EQ(models[1].clocking.clockToQ.maxDelay(), unloaded ? 4240 : 5420);
        EXPECT_EQ(audit(ref30, models, !unloaded), "");
        EXPECT_EQ(audit(ref0, models, true), "");
    }

    // Negative cases: a reference whose minimum the bound no longer clears by
    // 10%, or whose maximum exceeds the late bound, or a missing channel.
    const auto models = ctx->getRegisteredIoTiming(bidir, id_PAD, false);
    auto mutate = [](const json11::Json &base, const char *key, const char *extremum, const char *field,
                     const json11::Json &value) {
        auto root = base.object_items();
        auto bounds = root["bounds"].object_items();
        auto entry = bounds[key].object_items();
        auto ext = entry[extremum].object_items();
        ext[field] = value;
        entry[extremum] = ext;
        bounds[key] = entry;
        root["bounds"] = bounds;
        return json11::Json(root);
    };
    EXPECT_FALSE(audit(mutate(ref0, "write_data_early", "minimum", "value_ps", 1977.0), models, false).empty());
    EXPECT_FALSE(audit(mutate(ref0, "write_oe_early", "minimum", "value_ps", 2044.0), models, false).empty());
    EXPECT_FALSE(audit(mutate(ref30, "write_data_late", "maximum", "value_ps", 5281.0), models, true).empty());
    EXPECT_FALSE(audit(mutate(ref30, "write_oe_late", "maximum", "value_ps", 5421.0), models, true).empty());
    EXPECT_FALSE(audit(mutate(ref0, "write_data_early", "minimum", "clock_edge", "F"), models, false).empty());
    bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("0");
    const auto unloaded_models = ctx->getRegisteredIoTiming(bidir, id_PAD, false);
    EXPECT_FALSE(audit(mutate(ref0, "write_data_late", "maximum", "value_ps", 4151.0), unloaded_models, true).empty());
    EXPECT_FALSE(audit(mutate(ref0, "write_oe_late", "maximum", "value_ps", 4241.0), unloaded_models, true).empty());
    EXPECT_FALSE(audit(ref30, unloaded_models, true).empty());
    auto missing = ref0.object_items();
    auto missing_bounds = missing["bounds"].object_items();
    missing_bounds.erase("write_oe_early");
    missing["bounds"] = missing_bounds;
    EXPECT_FALSE(audit(json11::Json(missing), models, false).empty());

    // STA uses the early bound: with a hold requirement tight enough that the
    // pad sets the clock's hold slack, replacing the native models by the same
    // models with a zero early bound moves that slack by exactly 1780 ps.
    bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("30P");
    sdc("set_output_delay -clock memory -min -9.0 [get_ports {dq[0]}]\n"
        "set_output_delay -clock memory -max 1.0 [get_ports {dq[0]}]\n");
    auto hold_slack = [&]() {
        TimingAnalyser timing(ctx.get());
        timing.setup(false, false, true);
        return timing.get_timing_result().clock_hold_slack.at(clock->name);
    };
    const delay_t native = hold_slack();
    auto zeroed = ctx->getRegisteredIoTiming(bidir, id_PAD, false);
    for (auto &model : zeroed)
        model.clocking.clockToQ = DelayQuad(0, model.clocking.clockToQ.maxDelay());
    test_ctx->boundary_models[{bidir->name, false}] = zeroed;
    test_ctx->boundary_models[{bidir->name, true}] = ctx->getRegisteredIoTiming(bidir, id_PAD, true);
    test_ctx->native_models = false;
    const delay_t zero = hold_slack();
    EXPECT_LT(zero, 0);
    EXPECT_EQ(native - zero, 1780);
}

TEST_F(IoDelayTest, NativeSdrCaptureHasOnePadEdgeAndCompleteDataOeTiming)
{
    registered_boundaries();
    static_cast<IoBoundaryTestContext *>(ctx.get())->native_models = true;
    bidir->attrs[id_LOC] = std::string("PIN_V12");
    bidir->attrs[ctx->id("NEXTPNR_GPIO_TIMING_PROFILE")] = std::string("QUARTUS_17_0_2_RAMTEST");
    bidir->attrs[ctx->id("BOARD_MODEL_FAR_C")] = std::string("30P");
    ctx->bindBel(ctx->get_io_pin_bel(ctx->cyclonev->pin_find_name("V12")), bidir, STRENGTH_LOCKED);
    const auto read = ctx->getRegisteredIoTiming(bidir, id_PAD, true);
    ASSERT_EQ(read.size(), 1u);
    EXPECT_EQ(read.front().clocking.edge, RISING_EDGE);
    EXPECT_EQ(read.front().clocking.clock_port, id_CLKIN);
    EXPECT_EQ(read.front().clocking.hold.maxDelay(), -310);
    EXPECT_EQ(ctx->getRegisteredIoTiming(bidir, id_PAD, false).size(), 2u);
    TimingAnalyser timing(ctx.get()); timing.setup(true, false, true);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("read", "rise", true)), 5090);
    EXPECT_EQ(timing.get_setup_slack(boundary_key("write", "oe", false)), 580);
    auto private_ports = ctx->cells.at(bidir->name)->ports;
    EXPECT_FALSE(private_ports.count(ctx->id("PAD$timing$read$rise$register")));
    // An early external arrival used to pass with the mismatched -2180 ps
    // hold model. The native zero-delay input must flag this violation.
    sdc("set_input_delay -clock memory -min -2 [get_ports {dq[*]}]\n");
    timing.setup(false, false, true);
    EXPECT_EQ(timing.get_timing_result().clock_hold_slack.at(clock->name), -1690);
}

TEST_F(IoDelayTest, HarmonicOptionDoesNotBroadenExternalReferenceClockRates)
{
    auto *slow = net("slow_reference");
    slow->clkconstr = std::make_unique<ClockConstraint>(*clock->clkconstr);
    slow->clkconstr->period = DelayPair(20000);
    slow->clkconstr->high = slow->clkconstr->low = DelayPair(10000);
    clock->clkconstr->phase_group = slow->clkconstr->phase_group = ctx->id("pll");
    ctx->settings[ctx->id("timing/phaseRelatedHarmonicClocks")] = true;
    ASSERT_TRUE(phase_related_clocks(ctx.get(), clock->name, slow->name));
    sdc("set_input_delay -clock slow_reference -min 1 [get_ports din]\n"
        "set_input_delay -clock slow_reference -max 3 [get_ports din]\n");
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, RoutedRangesDoNotDependOnExternalIoConstraints)
{
    capture->disconnectPort(id_DATAIN);
    capture->connectPort(id_DATAIN,launch->getPort(id_Q));
    ctx->assign_ff_info(launch); ctx->assign_ff_info(capture);
    ctx->bindBel(ctx->labs[0].alms[0].ff_bels[0],launch,STRENGTH_USER);
    ctx->bindBel(ctx->labs[0].alms[1].ff_bels[0],capture,STRENGTH_USER);
    launch->pin_data[id_Q].bel_pins={id_Q};
    ctx->bindWire(ctx->getBelPinWire(launch->bel,id_Q),launch->getPort(id_Q),STRENGTH_USER);
    auto *models=static_cast<IoBoundaryTestContext *>(ctx.get());
    models->route_models[CellPortKey(capture->name,id_DATAIN)]=DelayQuad(1000,4000);
    TimingAnalyser timing(ctx.get()); timing.with_clock_skew=false;
    auto check=[&](bool ranges,bool io,delay_t hold) {
        models->routed_ranges=ranges;
        ctx->settings.erase(ctx->id("timing/io_delays"));
        if(io)ctx->settings[ctx->id("timing/io_delays")]=std::string("[]");
        timing.setup(false,false,true);
        EXPECT_EQ(timing.get_setup_slack(CellPortKey(capture->name,id_DATAIN)),10000-731-4000+196);
        EXPECT_EQ(timing.get_timing_result().clock_hold_slack.at(clock->name),hold);
    };
    check(false,false,731+4000-270); // Historical scalar path remains default.
    check(true,false,731+1000-270);  // Retain the supplied early bound without IO constraints.
    check(true,true,731+1000-270);
    check(false,true,731+1000-270);
    check(false,false,731+4000-270); // No cached mode after re-entry.
}

TEST_F(IoDelayTest, ClockEdgeRangesSelectEachRegisterEdgeAndPreserveManualOverrides)
{
    // Give the constrained clock a physical source so the native routing API
    // consumes the independently supplied clock intervals.
    auto *source = ff("clock_source");
    auto *auxiliary = net("clock_source_reference");
    auxiliary->clkconstr = std::make_unique<ClockConstraint>(*clock->clkconstr);
    source->disconnectPort(id_CLK);
    source->connectPort(id_CLK, auxiliary);
    source->disconnectPort(id_Q);
    source->connectPort(id_Q, clock);
    capture->disconnectPort(id_DATAIN);
    capture->connectPort(id_DATAIN, launch->getPort(id_Q));
    ctx->assignArchInfo();
    ctx->bindBel(ctx->labs[0].alms[2].ff_bels[0], source, STRENGTH_USER);
    ctx->bindBel(ctx->labs[0].alms[0].ff_bels[0], launch, STRENGTH_USER);
    ctx->bindBel(ctx->labs[0].alms[1].ff_bels[0], capture, STRENGTH_USER);
    for (auto *cell : {source, launch}) {
        cell->pin_data[id_Q].bel_pins = {id_Q};
        ctx->bindWire(ctx->getBelPinWire(cell->bel, id_Q), cell->getPort(id_Q), STRENGTH_USER);
    }
    auto *models = static_cast<IoBoundaryTestContext *>(ctx.get());
    models->route_models[CellPortKey(launch->name, id_CLK)] = DelayQuad(1000, 1100, 3000, 3200);
    models->route_models[CellPortKey(capture->name, id_CLK)] = DelayQuad(1200, 1400, 3500, 3900);
    models->route_models[CellPortKey(capture->name, id_DATAIN)] = DelayQuad(1000, 4000);
    ctx->settings[ctx->id("mistral/routed_delay_ranges")] = true;
    const auto option = ctx->id("mistral/clock_edge_ranges");
    const CellPortKey endpoint(capture->name, id_DATAIN);
    TimingAnalyser timing(ctx.get());
    timing.with_clock_skew = true;
    auto check = [&](TimingAnalyser &analysis, bool selected, bool launch_fall, bool capture_fall,
                     delay_t setup, delay_t hold) {
        ctx->settings[option] = selected;
        launch->pin_data[id_CLK].state = launch_fall ? PIN_INV : PIN_SIG;
        capture->pin_data[id_CLK].state = capture_fall ? PIN_INV : PIN_SIG;
        ctx->assignArchInfo();
        analysis.setup(false, false, true);
        EXPECT_EQ(analysis.get_setup_slack(endpoint), setup);
        EXPECT_EQ(analysis.get_timing_result().clock_hold_slack.at(clock->name), hold);
        std::vector<EndpointClockPairTiming> rows;
        ASSERT_TRUE(analysis.get_endpoint_clock_pair_timings(endpoint, rows));
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_EQ(rows.front().setup_margin, setup);
        EXPECT_EQ(rows.front().hold_margin, hold);
        EXPECT_EQ(rows.front().launch.edge, launch_fall ? FALLING_EDGE : RISING_EDGE);
        EXPECT_EQ(rows.front().capture.edge, capture_fall ? FALLING_EDGE : RISING_EDGE);
    };
    check(timing, false, false, false, 3465, -1439); // The ordinary envelope is preserved.
    check(timing, true, false, false, 5565, 1061);
    timing.set_route_delay(CellPortKey(launch->name, id_CLK), DelayPair(2000, 2100));
    timing.run(false, false, false, true);
    EXPECT_EQ(timing.get_setup_slack(endpoint), 4565);
    EXPECT_EQ(timing.get_timing_result().clock_hold_slack.at(clock->name), 2061);
    struct EdgeCase { bool launch_fall, capture_fall; delay_t setup, hold; };
    for (const auto &test : {EdgeCase{true, true, 5765, 561}, EdgeCase{false, true, 2865, 3561},
                             EdgeCase{true, false, -1535, 8061}}) {
        // A changed register polarity is a different timing graph. Re-entry
        // with unchanged clock events is exercised on `timing` separately.
        TimingAnalyser other(ctx.get());
        other.with_clock_skew = true;
        check(other, true, test.launch_fall, test.capture_fall, test.setup, test.hold);
    }
    check(timing, false, false, false, 3465, -1439);
    check(timing, true, false, false, 5565, 1061);
    ctx->settings[option] = false;
    std::vector<EndpointClockPairTiming> stale;
    EXPECT_FALSE(timing.get_endpoint_clock_pair_timings(endpoint, stale));
    EXPECT_THROW(timing.run(false, false, false, true), log_execution_error_exception);
    EXPECT_NO_THROW(timing.setup(false, false, true));
    EXPECT_EQ(timing.get_timing_result().clock_hold_slack.at(clock->name), -1439);
}

TEST_F(IoDelayTest, ClockEdgeRangesRequireFullRouteRanges)
{
    ctx->settings[ctx->id("mistral/clock_edge_ranges")] = true;
    EXPECT_THROW(TimingAnalyser(ctx.get()).setup(), log_execution_error_exception);
}

TEST_F(IoDelayTest, RoutedRangesAffectSkewAwareClockRoutes)
{
    capture->disconnectPort(id_DATAIN);
    capture->connectPort(id_DATAIN, launch->getPort(id_Q));
    ctx->assign_ff_info(launch);
    ctx->assign_ff_info(capture);
    ctx->bindBel(ctx->labs[0].alms[0].ff_bels[0], launch, STRENGTH_USER);
    ctx->bindBel(ctx->labs[0].alms[1].ff_bels[0], capture, STRENGTH_USER);
    launch->pin_data[id_Q].bel_pins = {id_Q};
    ctx->bindWire(ctx->getBelPinWire(launch->bel, id_Q), launch->getPort(id_Q), STRENGTH_USER);

    auto *clock_driver = ctx->createCell(ctx->id("clock_driver"), id_MISTRAL_BUF);
    clock_driver->addInput(id_A);
    clock_driver->addOutput(id_Q);
    clock_driver->connectPort(id_Q, clock);
    clock_driver->pin_data[id_Q].bel_pins = {id_COMBOUT};
    ctx->assign_comb_info(clock_driver);
    ctx->bindBel(ctx->labs[0].alms[9].lut_bels[0], clock_driver, STRENGTH_USER);
    ctx->bindWire(ctx->labs[0].alms[9].comb_out[0], clock, STRENGTH_USER);

    auto *models = static_cast<IoBoundaryTestContext *>(ctx.get());
    models->route_models[CellPortKey(capture->name, id_DATAIN)] = DelayQuad(1000, 4000);
    models->route_models[CellPortKey(launch->name, id_CLK)] = DelayQuad(1000, 2000);
    models->route_models[CellPortKey(capture->name, id_CLK)] = DelayQuad(3000, 4000);

    TimingAnalyser timing(ctx.get());
    timing.with_clock_skew = true;
    auto analyze = [&](bool ranges) {
        models->routed_ranges = ranges;
        ctx->settings.erase(ctx->id("timing/io_delays"));
        timing.setup(false, false, true);
        return std::make_pair(timing.get_setup_slack(CellPortKey(capture->name, id_DATAIN)),
                              timing.get_timing_result().clock_hold_slack.at(clock->name));
    };

    const auto scalar = analyze(false);
    const auto ranged = analyze(true);
    EXPECT_EQ(scalar.first, 7465);
    EXPECT_EQ(scalar.second, 2461);
    EXPECT_EQ(ranged.first, 6465);
    EXPECT_EQ(ranged.second, -1539);
}
