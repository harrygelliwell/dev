#include "model.h"

#include <algorithm>

std::string fx_name(const std::vector<FxModel>& chain, size_t i) {
    auto same = std::count_if(chain.begin(), chain.end(), [&](auto& o) { return o.plugin == chain[i].plugin; });
    return same > 1 ? std::to_string(i + 1) : chain[i].plugin;
}

std::string target_name(const Model& m, const ModTarget& t) {
    if (t.lfo) {
        for (auto& l : m.lfos)
            if (l.id == t.lfo) return l.name + " " + t.param;
        return "";
    }
    std::string owner = "master";
    const std::vector<FxModel>* chain = &m.master_fx;
    if (t.track) {
        auto it = std::find_if(m.tracks.begin(), m.tracks.end(), [&](auto& tr) { return tr.id == t.track; });
        if (it == m.tracks.end()) return "";
        owner = it->name;
        chain = &it->fx;
    }
    if (!t.fx) return owner + " " + t.param;
    for (size_t i = 0; i < chain->size(); i++) {
        if ((*chain)[i].id == t.fx) return owner + " " + fx_name(*chain, i) + " " + t.param;
    }
    return "";
}
