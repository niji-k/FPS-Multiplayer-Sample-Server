#pragma once

// The shared map file (task M1, decision A15). Standard library only (the test client
// compiles it). Format (text, meters, Y up, '#' comments):
//   bounds  minx miny minz  maxx maxy maxz          poses outside are rejected; miny is the kill height
//   box     cx cy cz  sx sy sz  yaw_deg pitch_deg   solid box: centre, full size, yaw about Y, then pitch about local X
//   spawn   x y z  yaw_deg                          feet position
// The server is strict: any bad line is an error and the server does not start.

#include "Geometry.h"

#include <istream>
#include <string>
#include <vector>

namespace fps
{
    struct MapBox
    {
        Float3 centre;
        Float3 size;      // Full size along the box's local axes.
        float yawDeg = 0.0f;
        float pitchDeg = 0.0f;
        Rotation rotation; // From yawDeg/pitchDeg.
    };

    struct MapSpawn
    {
        Float3 position;  // Feet.
        float yawDeg = 0.0f;
    };

    struct MapData
    {
        Float3 boundsMin;  // boundsMin.y is the kill height.
        Float3 boundsMax;
        std::vector<MapBox> boxes;
        std::vector<MapSpawn> spawns;

        // True if (x, z) is inside the bounds and y <= boundsMax.y. y below the kill
        // height is still "inside": falling there is a death, not a bad pose.
        bool InsideForPose(Float3 p) const
        {
            return p.x >= boundsMin.x && p.x <= boundsMax.x && p.z >= boundsMin.z && p.z <= boundsMax.z
                && p.y <= boundsMax.y;
        }
    };

    // Parses a map. Returns false if anything is wrong (errors name "<sourceName>:<line>").
    // Needs exactly one bounds line (min < max on every axis), at least one spawn,
    // boxes with positive sizes, and spawns inside the bounds above the kill height.
    bool ParseMap(std::istream& in, const std::string& sourceName, MapData* map, std::vector<std::string>* errors);

    // Opens and parses `path`. Returns false if it cannot be opened or has errors.
    bool LoadMapFile(const std::wstring& path, const std::string& sourceName, MapData* map,
                     std::vector<std::string>* errors);
}
