/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2018  gatecat <gatecat@ds0.me>
 *  Copyright (C) 2023  rowanG077 <goemansrowan@gmail.com>
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

#ifndef TIMING_H
#define TIMING_H

#include "nextpnr.h"
#include <optional>
#include <type_traits>

NEXTPNR_NAMESPACE_BEGIN

struct CellPortKey
{
    CellPortKey() {};
    CellPortKey(IdString cell, IdString port) : cell(cell), port(port) {};
    explicit CellPortKey(const PortRef &pr)
    {
        NPNR_ASSERT(pr.cell != nullptr);
        cell = pr.cell->name;
        port = pr.port;
    }
    IdString cell, port;
    unsigned int hash() const { return mkhash(cell.hash(), port.hash()); }
    inline bool operator==(const CellPortKey &other) const { return (cell == other.cell) && (port == other.port); }
    inline bool operator!=(const CellPortKey &other) const { return (cell != other.cell) || (port != other.port); }
    inline bool operator<(const CellPortKey &other) const
    {
        return cell == other.cell ? port < other.port : cell < other.cell;
    }
};

struct ClockDomainKey
{
    IdString clock;
    ClockEdge edge;
    ClockDomainKey(IdString clock_net, ClockEdge edge) : clock(clock_net), edge(edge) {};
    // probably also need something here to deal with constraints
    inline bool is_async() const { return clock == IdString(); }

    unsigned int hash() const { return mkhash(clock.hash(), int(edge)); }

    inline bool operator==(const ClockDomainKey &other) const { return (clock == other.clock) && (edge == other.edge); }
};

typedef int domain_id_t;

bool phase_related_clocks(const Context *ctx, IdString launch, IdString capture);

struct ClockDomainPairKey
{
    domain_id_t launch, capture;
    ClockDomainPairKey(domain_id_t launch, domain_id_t capture) : launch(launch), capture(capture) {};
    inline bool operator==(const ClockDomainPairKey &other) const
    {
        return (launch == other.launch) && (capture == other.capture);
    }
    unsigned int hash() const { return mkhash(launch, capture); }
};

// One registered endpoint's actual STA row, keyed by clocks rather than the
// analyser's internal domain IDs. Unrelated clocks have no setup window.
struct EndpointClockPairTiming
{
    using DelaySum = std::conditional_t<std::is_integral<delay_t>::value, int64_t, double>;
    ClockDomainKey launch, capture;
    bool setup_timed = false, hold_related = false;
    std::optional<delay_t> setup_window, setup_margin, hold_margin;
    DelaySum max_path_delay = 0, min_path_delay = 0;
    EndpointClockPairTiming(ClockDomainKey launch, ClockDomainKey capture) : launch(launch), capture(capture) {}
};

// Optional observations from the existing primitive clock check. These are
// collected from the check itself, never reconstructed from data-path Fmax.
struct PrimitiveClockTiming
{
    CellPortKey endpoint;
    IdString clock;
    PrimitiveClockRequirement requirement;
    DelayPair period, high, low, route;
    double actual_period = 0, actual_high = 0, actual_low = 0;
};

struct TimingAnalyser
{
  public:
    // Registered IO channels timed against a -reference_pin forwarded clock:
    // {combined corner by corner, combined by envelope}.
    std::pair<int, int> io_reference_channels() const { return {io_reference_corner_channels, io_reference_envelope_channels}; }
    TimingAnalyser(Context *ctx);

    void setup(bool update_net_timings = false, bool update_histogram = false, bool update_crit_paths = false);
    void run(bool update_route_delays = true, bool update_net_timings = false, bool update_histogram = false,
             bool update_crit_paths = false);

    // This is used when routers etc are not actually binding detailed routing (due to congestion or an abstracted
    // model), but want to re-run STA with their own calculated delays
    void set_route_delay(CellPortKey port, DelayPair value);

    float get_criticality(CellPortKey port) const { return ports.at(port).worst_crit; }
    float get_setup_slack(CellPortKey port) const { return ports.at(port).worst_setup_slack; }
    // Data arrival already includes clock-to-Q and upstream data arcs. A
    // maximum across launch domains is useful only for heuristic ranking;
    // required times and clock relationships still need full timing analysis.
    bool get_max_arrival(CellPortKey port, delay_t &value) const
    {
        auto found = ports.find(port);
        if (found == ports.end()) return false;
        delay_t latest = std::numeric_limits<delay_t>::lowest();
        for (const auto &tag : found->second.arrival)
            latest = std::max(latest, tag.second.value.maxDelay());
        if (latest == std::numeric_limits<delay_t>::lowest()) return false;
        value = latest;
        return true;
    }
    float get_domain_setup_slack(CellPortKey port) const
    {
        delay_t slack = std::numeric_limits<delay_t>::max();
        for (const auto &dp : ports.at(port).domain_pairs)
            slack = std::min(slack, domain_pairs.at(dp.first).worst_setup_slack);
        return slack;
    }
    // How much more setup slack this port has than the worst path of each
    // timed domain pair it is on, the least over those pairs: 0 on a pair's
    // critical path, max() on no timed pair. Unlike the slack itself this
    // ranks the critical paths of clocks with different periods alike, and
    // slowing the port's arc by less than its margin leaves the worst slack
    // of every timed pair, and so every clock's Fmax, as it was.
    delay_t get_setup_slack_margin(CellPortKey port) const
    {
        delay_t margin = std::numeric_limits<delay_t>::max();
        for (const auto &dp : ports.at(port).domain_pairs) {
            const auto &pair = domain_pairs.at(dp.first);
            if (pair.timed)
                margin = std::min(margin, dp.second.setup_slack - pair.worst_setup_slack);
        }
        return margin;
    }

    dict<std::pair<IdString, IdString>, delay_t> get_clock_delays() const { return clock_delays; }

    TimingResult &get_timing_result() { return result; }

    // After analysis with update_crit_paths=true, use complete setup windows,
    // including phase-related and external IO paths. Reconstructing slack
    // from Fmax scales a half-cycle margin and can omit physically related
    // crossings that do not contribute to Fmax.
    delay_t get_worst_setup_slack() const
    {
        delay_t worst = std::numeric_limits<delay_t>::max();
        for (const auto &clock : result.clock_setup_slack)
            worst = std::min(worst, clock.second);
        return worst;
    }

    // After setup(..., ..., true), return extra registered or constrained IO endpoint
    // paths. The count includes each domain pair's preserved legacy path.
    // This does not change the legacy Fmax, path or hold results.
    std::vector<CriticalPath> get_report_setup_paths(int count);

    // Complete, stable clock-pair coverage after full STA, or false with no
    // rows for loops, unknown clocks, incomplete tags or unregistered paths.
    // Path extrema are sums of native report segments in this analyser's
    // frame. Use a separate false-skew analyser for reference-free unrelated
    // extrema: true-skew backpointers can select a different launch register.
    bool get_endpoint_clock_pair_timings(CellPortKey endpoint, std::vector<EndpointClockPairTiming> &rows);
    // Explicit diagnostic export of the native setup backpointers. This does
    // not change endpoint coverage, timing classification or ordinary reports.
    bool get_endpoint_setup_paths(CellPortKey endpoint, std::vector<CriticalPath> &paths);

    bool observations_complete() const
    {
        return analysis_complete && !have_loops && !analysed_setup_only && !setup_only &&
               with_clock_skew == analysed_clock_skew;
    }
    bool collect_primitive_clock_timings = false;
    std::vector<PrimitiveClockTiming> primitive_clock_timings;

    // Enable analysis of clock skew between FFs.
    bool with_clock_skew = false;

    bool setup_only = false;
    bool have_loops = false;
    bool updated_domains = false;

  private:
    void init_ports();
    void get_cell_delays();
    void get_route_delays();
    DelayPair clock_route_delay(CellPortKey clock, ClockEdge edge) const;
    void check_primitive_clocks();
    void topo_sort();
    void setup_port_domains();
    void identify_related_domains();

    void reset_times();

    void walk_forward();
    void walk_backward();

    void compute_slack();
    void compute_criticality();

    // Walk the endpoint back to a startpoint and get back the input ports walked
    // and the startpoint.
    std::vector<PortRef> walk_crit_path(domain_id_t domain_pair, CellPortKey endpoint, bool longest_path);

    void build_detailed_net_timing_report();
    // longest_path indicate whether to follow the longest or shortest path from endpoint to startpoint
    // longest paths are interesting for setup violations and shortest paths are interesting for hold violations
    CriticalPath build_critical_path_report(domain_id_t domain_pair, CellPortKey endpoint, bool longest_path);
    void build_crit_path_reports();
    void build_slack_histogram_report();

    std::vector<CriticalPath> get_min_delay_violations();

    dict<domain_id_t, delay_t> max_delay_by_domain_pairs();

    // get the N worst endpoints for a given domain pair
    std::vector<CellPortKey> get_worst_eps(domain_id_t domain_pair, int count);

    // Set arrival/required times if more/less than the current value
    void set_arrival_time(CellPortKey target, domain_id_t domain, DelayPair arrival, int path_length,
                          CellPortKey prev = CellPortKey());
    void set_required_time(CellPortKey target, domain_id_t domain, DelayPair required, int path_length,
                           CellPortKey prev = CellPortKey());

    // To avoid storing the domain tag structure (which could get large when considering more complex constrained tag
    // cases), assign each domain an ID and use that instead
    // An arrival or required time entry. Stores both the min/max delays; and the traversal to reach them for critical
    // path reporting
    struct ArrivReqTime
    {
        DelayPair value;
        CellPortKey bwd_min, bwd_max;
        int path_length;
    };
    // Data per port-domain tuple
    struct PortDomainPairData
    {
        delay_t setup_slack = std::numeric_limits<delay_t>::max(), hold_slack = std::numeric_limits<delay_t>::max();
        int max_path_length = 0;
        float criticality = 0;
    };

    // A cell timing arc, used to cache cell timings and reduce the number of potentially-expensive Arch API calls
    struct CellArc
    {

        enum ArcType
        {
            COMBINATIONAL,
            SETUP,
            HOLD,
            CLK_TO_Q,
            STARTPOINT,
            ENDPOINT,
        } type;

        IdString other_port;
        DelayQuad value;
        // Clock polarity, not used for combinational arcs
        ClockEdge edge;

        CellArc(ArcType type, IdString other_port, DelayQuad value)
                : type(type), other_port(other_port), value(value), edge(RISING_EDGE) {};
        CellArc(ArcType type, IdString other_port, DelayQuad value, ClockEdge edge)
                : type(type), other_port(other_port), value(value), edge(edge) {};
    };

    // Timing data for every cell port
    struct PerPort
    {
        struct IoDelay
        {
            IdString clock;
            ClockEdge edge;
            DelayPair delay;
            // With -reference_pin, the delay is relative to a forwarded clock
            // pad: base is the constraint as written, and delay adds that
            // forwarder's routed clock ingress delay once routes are known.
            DelayPair base;
            std::optional<CellPortKey> reference_clock;
            ClockEdge reference_edge = RISING_EDGE;
            bool input = false;
        };
        std::optional<IoDelay> io_delay;
        // Private timing graph aliases; never inserted into Context or routed.
        struct TimingPort
        {
            PortInfo connection;
            std::optional<TimingClockingInfo> clocking;
            TimingPortClass cls = TMG_IGNORE;
        };
        std::unique_ptr<TimingPort> timing_port;
        CellPortKey cell_port;
        PortType type;
        // per domain timings
        dict<domain_id_t, ArrivReqTime> arrival;
        dict<domain_id_t, ArrivReqTime> required;
        dict<domain_id_t, PortDomainPairData> domain_pairs;
        // cell timing arcs to (outputs)/from (inputs)  from this port
        std::vector<CellArc> cell_arcs;
        // routing delay into this port (input ports only)
        DelayPair route_delay{0};
        DelayQuad route_delay_quad{0};
        // worst criticality and slack across domain pairs
        float worst_crit = 0;
        delay_t worst_setup_slack = std::numeric_limits<delay_t>::max(),
                worst_hold_slack = std::numeric_limits<delay_t>::max();
    };

    struct PerDomain
    {
        PerDomain(ClockDomainKey key) : key(key) {};
        ClockDomainKey key;
        // these are pairs (signal port; clock port)
        std::vector<std::pair<CellPortKey, IdString>> startpoints, endpoints;
    };

    struct PerDomainPair
    {
        PerDomainPair(ClockDomainPairKey key) : key(key) {};
        ClockDomainPairKey key;
        DelayPair period{0};
        bool timed = false;
        delay_t multicycle_extra = 0; // included in period; setup only
        delay_t worst_setup_slack, worst_hold_slack;
    };

    CellInfo *cell_info(const CellPortKey &key);
    PortInfo &port_info(const CellPortKey &key);
    TimingPortClass port_timing_class(const CellInfo *cell, IdString port, int &count) const;
    TimingClockingInfo port_clocking_info(const CellInfo *cell, IdString port, int index) const;
    void refresh_io_reference_delays();
    RegisteredIoTiming io_reference_forwarder(const std::string &reference, NetInfo *clock, ClockEdge edge,
                                              IdString constrained);
    RegisteredIoTiming correlate_io_with_forwarder(const RegisteredIoTiming &data, const RegisteredIoTiming &forwarder,
                                                   bool input, const CellInfo *cell);
    int io_reference_corner_channels = 0, io_reference_envelope_channels = 0;
    std::vector<CellPortKey> io_reference_ports;
    pool<CellPortKey> io_reference_clocks;
    void add_registered_io_boundary(CellInfo *cell, IdString pad, bool input, const RegisteredIoTiming &model,
                                    const PerPort::IoDelay &constraint);
    std::vector<std::unique_ptr<NetInfo>> timing_nets;

    domain_id_t domain_id(IdString cell, IdString clock_port, ClockEdge edge);
    domain_id_t domain_id(const NetInfo *net, ClockEdge edge);
    domain_id_t domain_pair_id(domain_id_t launch, domain_id_t capture);

    void copy_domains(const CellPortKey &from, const CellPortKey &to, bool backwards);

    [[maybe_unused]] static const std::string arcType_to_str(CellArc::ArcType typ);

    dict<CellPortKey, PerPort> ports;
    dict<ClockDomainKey, domain_id_t> domain_to_id;
    dict<ClockDomainPairKey, domain_id_t> pair_to_id;
    std::vector<PerDomain> domains;
    std::vector<PerDomainPair> domain_pairs;
    dict<std::pair<IdString, IdString>, delay_t> clock_delays;

    std::vector<CellPortKey> topological_order;

    domain_id_t async_clock_id;

    Context *ctx;

    TimingResult result;
    bool analysis_complete = false;
    bool analysed_clock_skew = false, analysed_setup_only = false;
    bool clock_edge_ranges = false;
};

// Perform timing analysis and optionaly print out slack histogram, fmax and critical paths
bool timing_analysis(Context *ctx, bool slack_histogram = true, bool print_fmax = true, bool print_path = false,
                     bool warn_on_failure = false, bool update_results = false);

NEXTPNR_NAMESPACE_END

#endif
