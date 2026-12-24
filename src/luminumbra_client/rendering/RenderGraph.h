#pragma once

// Declarative frame graph used by RenderPipeline's stage dispatcher. Nodes declare the named
// render resources they read and write, including the snapshots consumed by water, god rays
// and weather. A scheduler topologically
// orders the nodes from those declared dependencies; a validator proves the declaration is
// internally consistent (no read-before-write; every latest-writer edge resolves to a real prior
// writer).
//
// The graph drives render_frame through the executor table. Runtime stage tracing
// asserts that the scheduled declaration and executed order stay identical;
// validation catches missing resource dependencies, and the god-rays contract
// verifies that god rays use their pre-foliage snapshot under both weather branches.
//
// PRUNING. For each frame the graph can turn the declared reads and writes plus a few per-frame
// facts (which nodes have no work, which outputs an outside consumer reads) into a plan that
// lists the nodes whose outputs nobody consumes. A node is skipped only when no live node reads
// anything it wrote; roots (final presentation, the exposure meter) always stay live.
//
// DETERMINISM. Pure CPU ordering logic over resource NAME strings. No GL, no sim, no readback.
// Render-only observability -- it can never feed world_hash; the server never
// even constructs it.

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

// One frame-graph stage: its stable id, the named resources it consumes/produces, and whether its
// GL work is runtime-gated. `latest_writer_reads` is a read whose ORDERING pins to the LAST prior
// writer of the resource (for example the dedicated pre-foliage god-ray snapshot), distinct
// from a plain `reads`, which only requires some prior writer.
struct RenderGraphNode {
    std::string name;
    std::vector<std::string> reads;
    std::vector<std::string> writes;
    std::vector<std::string> latest_writer_reads;
    bool conditional = false; // GL work is runtime-gated; still holds a fixed slot in the order
};

// Facts about one frame that the static declaration cannot know.
struct RenderGraphFrameInputs {
    // Idle nodes (for example water with an empty draw list) demand no earlier outputs.
    std::vector<std::string> idle_nodes;
    // Nodes whose output a consumer outside the graph reads this frame (for example a capture
    // that samples the opaque snapshot). They stay live.
    std::vector<std::string> externally_consumed;
};

// The per-frame result: the scheduled nodes split into live, idle and pruned, each in schedule
// order. `pruned` holds the nodes with work whose outputs nobody reads. `unknown_inputs` lists
// names in the frame inputs that match no node; callers should treat a non-empty list as a
// declaration bug and skip nothing.
struct RenderGraphPlan {
    std::vector<std::string> live;
    std::vector<std::string> idle;
    std::vector<std::string> pruned;
    std::vector<std::string> unknown_inputs;
    // Captures can read a live producer's attachments after the last scheduled reader.
    std::vector<std::string> external_outputs;

    bool prunes(const std::string& name) const {
        return std::find(pruned.begin(), pruned.end(), name) != pruned.end();
    }
    // True when the node is live this frame: it has work and something reads its output.
    bool runs(const std::string& name) const {
        return std::find(live.begin(), live.end(), name) != live.end();
    }
    // Comma separated pruned node names, or "none". For logs and diagnostics.
    std::string describe_pruned() const {
        if (pruned.empty())
            return "none";
        std::string text;
        for (const std::string& name : pruned) {
            if (!text.empty())
                text += ", ";
            text += name;
        }
        return text;
    }
};

// What the pipeline knows about one frame, before it is mapped onto graph node names. Keeping
// the mapping here (pure CPU, no GL) lets the conditional stages be tested without a context.
struct FrameGraphFacts {
    bool water_has_draws = false;      // the prepared water draw list is not empty
    bool glass_has_work = false;       // glass panes with their quad VAO, or static glass meshes
    bool glass_can_resolve = true;     // the resolve stage can run (fullscreen quad, usable shader)
    bool glass_capture_active = false; // a diagnostic capture reads the accumulation draws
    bool snapshot_read_outside = false; // terrain coverage or water visibility reads the snapshot
    bool weather_overlay_runs = true;
    bool god_rays_run = true;
    bool aerial_runs = true;
    bool froxels_enabled = true;
    bool lighting_readback = false;
    bool force_snapshot = false;
    bool deferred_only = false;
};

// Map the frame facts onto the graph's per-frame inputs. Glass resolve is the only reader of the
// accumulation targets, so when it cannot run the accumulation is pruned unless a capture
// records its draws.
inline RenderGraphFrameInputs BuildFrameGraphInputs(const FrameGraphFacts& facts) {
    RenderGraphFrameInputs inputs;
    if (facts.deferred_only) {
        // Reduced diagnostic captures omit forward contributors even when they have work.
        inputs.idle_nodes = {"plant_procgen",
                             "ground_decals",
                             "water",
                             "waterfall",
                             "glass_oit_accum",
                             "glass_oit_resolve",
                             "foliage",
                             "weather_opaque_snapshot",
                             "weather_overlay",
                             "particles"};
    } else {
        if (!facts.water_has_draws) {
            inputs.idle_nodes.push_back("water");
        }
        if (!facts.weather_overlay_runs) {
            inputs.idle_nodes.push_back("weather_overlay");
        }
        if (!facts.glass_has_work) {
            inputs.idle_nodes.push_back("glass_oit_accum");
        }
        if (!facts.glass_has_work || !facts.glass_can_resolve) {
            inputs.idle_nodes.push_back("glass_oit_resolve");
        }
        if (facts.glass_capture_active) {
            inputs.externally_consumed.push_back("glass_oit_accum");
        }
    }
    if (!facts.god_rays_run) {
        inputs.idle_nodes.push_back("god_rays");
    }
    if (!facts.aerial_runs) {
        inputs.idle_nodes.push_back("aerial");
    }
    if (!facts.froxels_enabled) {
        inputs.idle_nodes.push_back("froxel_inject");
        inputs.idle_nodes.push_back("froxel_integrate");
    }
    if (facts.lighting_readback) {
        // Terrain coverage reads the light sources after the normal shading passes.
        inputs.externally_consumed.push_back("shadow");
        inputs.externally_consumed.push_back("ssao_blur");
        inputs.externally_consumed.push_back("froxel_integrate");
    }
    if (facts.snapshot_read_outside || facts.force_snapshot) {
        inputs.externally_consumed.push_back("opaque_snapshot");
    }
    return inputs;
}

// The ordered declaration + the schedule/validation derived from it.
class RenderGraph {
public:
    void add(RenderGraphNode node) {
        m_nodes.push_back(std::move(node));
    }
    const std::vector<RenderGraphNode>& nodes() const {
        return m_nodes;
    }
    std::size_t size() const {
        return m_nodes.size();
    }

    // Stable topological order. Edges are derived from the declared resource flow:
    //   RAW: a read of R depends on the most-recent prior WRITER of R;
    //   WAW: writer_i of R depends on writer_{i-1} of R (writers of a target stay in authored
    //   order); latest_writer_reads: same RAW edge, but the validator also PINS the identity of
    //   that writer.
    // Ties (nodes with all dependencies already satisfied and no edge between them -- e.g. shadow
    // vs g-buffer, which share no resource) break on AUTHORED INDEX, matching render_frame's chosen
    // linearization of the partial order. A well-formed authored graph therefore schedules to
    // exactly its authored order; a MIS-declared dependency (a read whose only producer is authored
    // later) forces a reorder that diverges from the golden trace, or a cycle that empties the
    // schedule -- either way the gate catches it.
    std::vector<std::string> schedule() const {
        const std::size_t n = m_nodes.size();
        std::vector<std::vector<std::size_t>> succ(n);
        std::vector<int> indeg(n, 0);
        auto add_edge = [&](std::size_t from, std::size_t to) {
            if (from == to)
                return;
            succ[from].push_back(to);
            ++indeg[to];
        };
        // Build RAW + WAW + latest-writer edges by walking authored order and tracking, for each
        // resource, the sequence of writer indices seen so far.
        for (std::size_t i = 0; i < n; ++i) {
            auto latest_writer = [&](const std::string& res) -> long {
                long w = -1;
                for (std::size_t j = 0; j < i; ++j) {
                    const RenderGraphNode& p = m_nodes[j];
                    if (std::find(p.writes.begin(), p.writes.end(), res) != p.writes.end())
                        w = static_cast<long>(j);
                }
                return w;
            };
            for (const std::string& r : m_nodes[i].reads) {
                const long w = latest_writer(r);
                if (w >= 0)
                    add_edge(static_cast<std::size_t>(w), i);
            }
            for (const std::string& r : m_nodes[i].latest_writer_reads) {
                const long w = latest_writer(r);
                if (w >= 0)
                    add_edge(static_cast<std::size_t>(w), i);
            }
            for (const std::string& wres : m_nodes[i].writes) {
                const long prev = latest_writer(wres); // previous writer of this same target
                if (prev >= 0)
                    add_edge(static_cast<std::size_t>(prev), i);
            }
        }
        // Kahn's algorithm, always draining the READY node of LOWEST authored index.
        std::vector<std::string> order;
        order.reserve(n);
        std::vector<char> done(n, 0);
        for (std::size_t emitted = 0; emitted < n; ++emitted) {
            long pick = -1;
            for (std::size_t i = 0; i < n; ++i) {
                if (!done[i] && indeg[i] == 0) {
                    pick = static_cast<long>(i);
                    break;
                }
            }
            if (pick < 0)
                break; // cycle: leave the schedule short so the gate fails loudly
            const std::size_t p = static_cast<std::size_t>(pick);
            done[p] = 1;
            indeg[p] = -1;
            order.push_back(m_nodes[p].name);
            for (std::size_t s : succ[p])
                --indeg[s];
        }
        return order;
    }

    // Internal-consistency violations (empty == valid):
    //   * a plain read of a resource that NO authored-earlier node writes (read-before-write);
    //   * a latest_writer_read with no prior writer at all (the dynamic edge can't resolve).
    // Reads of EXTERNAL inputs (never written by any node) are declared as such by simply not
    // listing them -- only resources some node writes are graph-internal and checkable.
    std::vector<std::string> validate() const {
        std::vector<std::string> violations;
        auto writes_before = [&](const std::string& res, std::size_t before) {
            for (std::size_t j = 0; j < before; ++j) {
                const RenderGraphNode& p = m_nodes[j];
                if (std::find(p.writes.begin(), p.writes.end(), res) != p.writes.end())
                    return true;
            }
            return false;
        };
        auto written_anywhere = [&](const std::string& res) {
            for (const RenderGraphNode& p : m_nodes) {
                if (std::find(p.writes.begin(), p.writes.end(), res) != p.writes.end())
                    return true;
            }
            return false;
        };
        for (std::size_t i = 0; i < m_nodes.size(); ++i) {
            const RenderGraphNode& node = m_nodes[i];
            for (const std::string& r : node.reads) {
                // A graph-internal resource (written by some node) must be written BEFORE this
                // read.
                if (written_anywhere(r) && !writes_before(r, i)) {
                    violations.push_back(node.name + " reads '" + r +
                                         "' before any node writes it");
                }
            }
            for (const std::string& r : node.latest_writer_reads) {
                if (!writes_before(r, i)) {
                    violations.push_back(node.name + " latest-writer-reads '" + r +
                                         "' but no prior node writes it");
                }
            }
        }
        return violations;
    }

    // The name of the last node BEFORE `consumer` (authored order) that writes `resource`, or ""
    // if none -- the concrete resolution of a latest_writer_reads edge. Pruning a conditional
    // writer (e.g. the weather snapshot when no weather ran) shifts this to the earlier snapshot,
    // which is exactly the god-rays runtime behavior this models.
    std::string latest_writer_of(const std::string& resource, const std::string& consumer) const {
        std::string writer;
        for (const RenderGraphNode& node : m_nodes) {
            if (node.name == consumer)
                break;
            if (std::find(node.writes.begin(), node.writes.end(), resource) != node.writes.end()) {
                writer = node.name;
            }
        }
        return writer;
    }

    // Declare that `name` always has an effect outside the graph (the swapchain, the exposure
    // readback), so it is live whatever else is pruned. Returns false for an unknown node.
    bool declare_root(const std::string& name) {
        if (!has_node(name))
            return false;
        if (std::find(m_roots.begin(), m_roots.end(), name) == m_roots.end())
            m_roots.push_back(name);
        return true;
    }
    // An exported resource demands its final value, including the last active writer when
    // a conditional overwrite is idle. Its storage must survive through the end of the frame.
    bool declare_output(const std::string& resource) {
        for (const auto& node : m_nodes) {
            if (std::find(node.writes.begin(), node.writes.end(), resource) != node.writes.end()) {
                if (!is_output(resource))
                    m_outputs.push_back(resource);
                return true;
            }
        }
        return false;
    }
    bool is_output(const std::string& resource) const {
        return std::find(m_outputs.begin(), m_outputs.end(), resource) != m_outputs.end();
    }
    // Declare that `name` fully replaces the listed resources it writes (a copy, not a blend).
    // Earlier writers of a replaced resource are then not kept alive by later readers. A write
    // that is not declared here is treated as a read-modify-write that keeps earlier writers
    // alive. Returns false for an unknown node.
    bool declare_overwrites(const std::string& name, std::vector<std::string> resources) {
        if (!has_node(name))
            return false;
        m_overwrites[name] = std::move(resources);
        return true;
    }

    // Walk backwards from terminal resources and side effects. Live nodes demand their
    // inputs and blend destinations. Full overwrites end demand for the previous version.
    RenderGraphPlan plan_frame(const std::vector<std::string>& order,
                               const RenderGraphFrameInputs& inputs) const {
        RenderGraphPlan plan;
        auto listed = [](const std::vector<std::string>& list, const std::string& name) {
            return std::find(list.begin(), list.end(), name) != list.end();
        };
        for (const std::string& name : inputs.idle_nodes) {
            if (!has_node(name))
                plan.unknown_inputs.push_back(name);
        }
        for (const std::string& name : inputs.externally_consumed) {
            if (!has_node(name))
                plan.unknown_inputs.push_back(name);
        }
        if (!plan.unknown_inputs.empty()) {
            plan.live = order;
            return plan;
        }
        std::vector<char> live(order.size(), 0);
        std::vector<std::string> demanded = m_outputs;
        for (std::size_t k = order.size(); k-- > 0;) {
            const RenderGraphNode* node = find_node(order[k]);
            if (node == nullptr || listed(inputs.idle_nodes, node->name))
                continue;
            const bool external = listed(inputs.externally_consumed, node->name);
            bool is_live = external || listed(m_roots, node->name);
            for (const std::string& written : node->writes) {
                if (external && !listed(plan.external_outputs, written))
                    plan.external_outputs.push_back(written);
                if (listed(demanded, written))
                    is_live = true;
            }
            if (!is_live)
                continue;
            live[k] = 1;
            const auto overwritten = m_overwrites.find(node->name);
            const bool has_overwrites = overwritten != m_overwrites.end();
            if (has_overwrites) {
                for (const std::string& resource : overwritten->second) {
                    demanded.erase(std::remove(demanded.begin(), demanded.end(), resource),
                                   demanded.end());
                }
            }
            // A write that is not a declared overwrite blends over the earlier contents, so a
            // live node demands those contents even when nothing reads the resource after it.
            for (const std::string& written : node->writes) {
                if (has_overwrites && listed(overwritten->second, written))
                    continue;
                if (!listed(demanded, written))
                    demanded.push_back(written);
            }
            for (const std::vector<std::string>* reads :
                 {&node->reads, &node->latest_writer_reads}) {
                for (const std::string& resource : *reads) {
                    if (!listed(demanded, resource))
                        demanded.push_back(resource);
                }
            }
        }
        for (std::size_t k = 0; k < order.size(); ++k) {
            if (listed(inputs.idle_nodes, order[k]))
                plan.idle.push_back(order[k]);
            else if (live[k])
                plan.live.push_back(order[k]);
            else
                plan.pruned.push_back(order[k]);
        }
        return plan;
    }
    RenderGraphPlan plan_frame(const RenderGraphFrameInputs& inputs) const {
        return plan_frame(schedule(), inputs);
    }

    // Remove a node by name (used to model a conditional stage that did not run this frame).
    void prune(const std::string& name) {
        m_nodes.erase(
            std::remove_if(m_nodes.begin(),
                           m_nodes.end(),
                           [&](const RenderGraphNode& node) { return node.name == name; }),
            m_nodes.end());
    }

    const RenderGraphNode* find_node(const std::string& name) const {
        for (const RenderGraphNode& node : m_nodes) {
            if (node.name == name)
                return &node;
        }
        return nullptr;
    }

private:
    bool has_node(const std::string& name) const {
        return find_node(name) != nullptr;
    }

    std::vector<RenderGraphNode> m_nodes;
    std::vector<std::string> m_roots;
    std::vector<std::string> m_outputs;
    std::map<std::string, std::vector<std::string>> m_overwrites;
};

/// The canonical Luminumbra frame graph: render_frame's authored dispatch sequence as data.
///
/// Node names and order match the RenderPipeline::record_frame_stage calls in render_frame.
/// Resource names are the load-bearing render targets; external inputs such as meshes, LUTs,
/// and the camera are intentionally omitted from reads so validation checks graph-internal
/// producer/consumer ordering.
inline RenderGraph BuildLuminumbraFrameGraph(bool authored_static = false) {
    RenderGraph g;
    // The four G-buffer color attachments, written by the geometry stage and any stage that draws
    // into the same G-buffer afterward (plant / far-field), read by SSAO + lighting.
    const std::vector<std::string> gbuf_color = {
        "gbuffer.position", "gbuffer.normal_material", "gbuffer.albedo", "gbuffer.metallic_ao"};
    auto gbuf_all = [&](bool include_authored = true, bool include_motion = true) {
        std::vector<std::string> v = gbuf_color;
        if (authored_static && include_authored)
            v.push_back("gbuffer.authored_surface");
        v.push_back("gbuffer.depth");
        if (include_motion)
            v.push_back("gbuffer.motion_vectors");
        return v;
    };

    // 1. Shadow cascades. Reads terrain (external); writes the cascade depth array
    // + ( , ) the tinted-transmission cascade the glass
    // occluder sub-pass fills (white = identity when no glass exists).
    g.add({"shadow", {}, {"shadow.depth_array", "shadow.tint_array"}, {}, false});
    // The deferred geometry pass writes material, motion and depth attachments.
    g.add({"gbuffer", {}, gbuf_all(), {}, false});
    // 2a/2b: procedural plants + experimental far-field raymarch draw into the SAME G-buffer,
    // depth-tested against gbuffer.depth (they read depth, over-write color + depth).
    g.add({"plant_procgen", {"gbuffer.depth"}, gbuf_all(true, false), {}, true});
    // 2c: pheromone ground decals additively tint the ALBEDO attachment only.
    g.add({"ground_decals", {"gbuffer.albedo"}, {"gbuffer.albedo"}, {}, true});
    // 3: SSAO reads position+normal, writes raw; blur reads raw, writes blur.
    g.add({"ssao",
           {"gbuffer.position", "gbuffer.normal_material", "gbuffer.depth"},
           {"ssao.raw"},
           {},
           false});
    g.add(
        {"ssao_blur", {"ssao.raw", "gbuffer.position", "gbuffer.depth"}, {"ssao.blur"}, {}, false});
    // 4: Lighting consumes the G-buffer + shadows + AO, writes the lit color + its own depth.
    {
        auto reads = gbuf_all(true, false);
        reads.push_back("shadow.depth_array");
        reads.push_back("shadow.tint_array"); //  the glass transmission multiply
        reads.push_back("ssao.blur");
        g.add({"lighting", reads, {"lighting.color", "lighting.depth"}, {}, false});
    }
    // 5: blit the G-buffer depth into the lighting FBO so sky + water share occlusion.
    g.add({"depth_blit_to_lighting", {"gbuffer.depth"}, {"lighting.depth"}, {}, false});
    // 6: skybox draws the sky where depth == far (reads lighting.depth + gbuffer.depth for the
    // half-res cloud composite), blending into lighting.color.
    g.add({"skybox", {"lighting.depth", "gbuffer.depth"}, {"lighting.color"}, {}, false});
    // 7: snapshot #1 of the lit opaque+sky color, then water blends over it.
    g.add({"opaque_snapshot", {"lighting.color"}, {"lighting.opaque_color"}, {}, false});
    g.add({"water",
           {"lighting.opaque_color", "lighting.depth", "gbuffer.depth"},
           {"lighting.color", "gbuffer.motion_vectors"},
           {},
           true});
    // 7-W: waterfall veils blend over the lit scene, depth-tested.
    g.add({"waterfall", {"lighting.depth"}, {"lighting.color"}, {}, true});
    // WBOIT glass — panes accumulate into oit.accum/
    // oit.reveal (depth-tested vs the shared lighting depth, refraction from the
    // pre-water opaque snapshot), then the resolve composites over lighting.color
    // BEFORE the weather snapshot so god-rays/weather see resolved glass.
    g.add({"glass_oit_accum",
           {"lighting.depth", "lighting.opaque_color", "gbuffer.depth", "gbuffer.motion_vectors"},
           {"oit.accum", "oit.reveal"},
           {},
           true});
    g.add({"glass_oit_resolve", {"oit.accum", "oit.reveal"}, {"lighting.color"}, {}, true});
    // Preserve resolved scene colors for ray-source sampling independently of weather.
    // Reuse the existing snapshot texture; grass then alpha-occludes shafts before grading.
    g.add({"god_rays_opaque_snapshot", {"lighting.color"}, {"lighting.opaque_color"}, {}, true});
    g.add({"god_rays",
           {"lighting.color", "gbuffer.depth"},
           {"lighting.color"},
           {"lighting.opaque_color"},
           false});
    // Ground-cover color must receive weather and aerial composition with the terrain.
    // Short blades use the underlying G-buffer surface for fog/wetness reconstruction.
    // Their depth writes still occlude subsequent depth-tested particles.
    g.add({"foliage",
           {"lighting.depth"},
           {"lighting.color", "lighting.depth", "gbuffer.motion_vectors"},
           {},
           true});
    // 7a: snapshot #2 (only when the weather overlay runs), then the weather overlay reads it.
    g.add({"weather_opaque_snapshot", {"lighting.color"}, {"lighting.opaque_color"}, {}, true});
    g.add({"weather_overlay",
           {"lighting.opaque_color", "gbuffer.depth", "gbuffer.normal_material"},
           {"lighting.color"},
           {},
           false});
    //  rendering (,  ): the froxel media volume — inject
    // (density + in-scatter per froxel, sampling the shadow depth AND the  tint
    // cascade for colored shafts) then front-to-back integrate. The aerial stage
    // composes the integrated volume (: extends the analytic, never
    // replaces it). Quality 0 (default) leaves both stages as zero-GL no-ops.
    g.add({"froxel_inject",
           {"shadow.depth_array", "shadow.tint_array"},
           {"froxel.scatter"},
           {},
           true});
    g.add({"froxel_integrate", {"froxel.scatter"}, {"froxel.integrated"}, {}, true});
    // 7b: aerial-perspective in-scatter over the lit scene (+ the froxel compose).
    g.add({"aerial",
           {"lighting.color", "gbuffer.depth", "froxel.integrated"},
           {"lighting.color"},
           {},
           true});
    // TAAU resolve of the opaque lit color before the transparent particle/lightning composite.
    g.add({"taau_resolve",
           {"lighting.color", "gbuffer.depth", "gbuffer.motion_vectors"},
           {"lighting.color"},
           {},
           true});
    // mean-log-luminance meter of the resolved lit scene ->
    // the AsyncReadbackRing (consumed next prepare_frame). The first BORN-graph-
    // native stage: it exists as a node + executor entry, never in a hand script.
    g.add({"luminance_meter", {"lighting.color"}, {"exposure.meter"}, {}, true});
    // 8 / 8b: particles then lightning composite over the lit target.
    g.add({"particles",
           {"lighting.depth",
            "gbuffer.depth",
            "gbuffer.normal_material",
            "gbuffer.albedo",
            "shadow.depth_array"},
           {"lighting.color", "gbuffer.motion_vectors"},
           {},
           true});
    g.add({"lightning_overlay", {"lighting.color", "gbuffer.depth"}, {"lighting.color"}, {}, true});
    // 9: final blit of the lit color to the swapchain (or offscreen preview target).
    g.add({"final_blit", {"lighting.color"}, {"swapchain.color"}, {}, false});
    // Debug-view override (default-OFF) re-writes the swapchain with a single G-buffer channel.
    g.add({"debug_view", gbuf_all(false), {"swapchain.color"}, {}, true});

    // Presentation and the next frame's exposure readback consume the final values.
    g.declare_output("swapchain.color");
    g.declare_output("exposure.meter");
    // The three snapshot stages copy the lit color over the shared opaque texture, so a reader
    // after a later snapshot never keeps an earlier one alive.
    g.declare_overwrites("opaque_snapshot", {"lighting.opaque_color"});
    g.declare_overwrites("god_rays_opaque_snapshot", {"lighting.opaque_color"});
    g.declare_overwrites("weather_opaque_snapshot", {"lighting.opaque_color"});
    return g;
}

} // namespace Luminumbra::Rendering
