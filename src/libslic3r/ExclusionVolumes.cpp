#include "ExclusionVolumes.hpp"

#include <cmath>
#include <cstdlib>

#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/algorithm/string/trim.hpp>

namespace Slic3r {

static bool parse_number(std::string token, double &value)
{
    boost::algorithm::trim(token);
    if (token.empty())
        return false;
    const char *begin = token.c_str();
    char       *end   = nullptr;
    value = std::strtod(begin, &end);
    return end == begin + token.size() && std::isfinite(value);
}

bool parse_exclusion_volumes(const std::vector<std::string> &values, ExclusionVolumes &out, std::string *error)
{
    out.clear();
    for (size_t i = 0; i < values.size(); ++i) {
        std::string value = values[i];
        boost::algorithm::trim(value);
        // Le righe vuote (per esempio un a capo finale nel campo della GUI) non sono zone.
        if (value.empty())
            continue;

        std::vector<std::string> tokens;
        boost::algorithm::split(tokens, value, boost::algorithm::is_any_of(","));

        auto fail = [&](const std::string &reason) {
            if (error != nullptr)
                *error = "\"" + value + "\": " + reason;
            return false;
        };

        if (tokens.size() != 6)
            return fail("expected 6 values \"xmin,ymin,zmin,xmax,ymax,zmax\"");

        double v[6];
        for (size_t j = 0; j < 6; ++j)
            if (!parse_number(tokens[j], v[j]))
                return fail("\"" + tokens[j] + "\" is not a number");

        const Vec3d min(v[0], v[1], v[2]);
        const Vec3d max(v[3], v[4], v[5]);
        for (int axis = 0; axis < 3; ++axis)
            if (min[axis] >= max[axis])
                return fail(std::string("min must be lower than max on ") + "XYZ"[axis]);

        out.emplace_back(min, max);
    }
    return true;
}

ExclusionVolumes parse_exclusion_volumes(const std::vector<std::string> &values)
{
    ExclusionVolumes volumes;
    for (const std::string &value : values) {
        ExclusionVolumes one;
        if (parse_exclusion_volumes({ value }, one) && !one.empty())
            volumes.push_back(one.front());
    }
    return volumes;
}

bool exclusion_volume_contains(const BoundingBoxf3 &volume, const Vec3d &point)
{
    for (int axis = 0; axis < 3; ++axis)
        if (!(point[axis] > volume.min[axis] && point[axis] < volume.max[axis]))
            return false;
    return true;
}

int find_exclusion_volume(const ExclusionVolumes &volumes, const Vec3d &point)
{
    for (size_t i = 0; i < volumes.size(); ++i)
        if (exclusion_volume_contains(volumes[i], point))
            return int(i);
    return -1;
}

bool exclusion_volume_intersects(const BoundingBoxf3 &volume, const BoundingBoxf3 &box)
{
    for (int axis = 0; axis < 3; ++axis)
        if (!(box.min[axis] < volume.max[axis] && box.max[axis] > volume.min[axis]))
            return false;
    return true;
}

} // namespace Slic3r
