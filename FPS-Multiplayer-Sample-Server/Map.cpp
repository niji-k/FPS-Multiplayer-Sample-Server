#include "Map.h"

#include <fstream>
#include <locale>
#include <sstream>

namespace fps
{
    bool ParseMap(std::istream& in, const std::string& sourceName, MapData* map, std::vector<std::string>* errors)
    {
        MapData result;
        bool hasBounds = false;
        const std::size_t errorsBefore = errors->size();
        std::string line;
        int lineNumber = 0;
        while (std::getline(in, line))
        {
            ++lineNumber;
            const std::size_t hash = line.find('#');
            if (hash != std::string::npos)
                line.erase(hash);

            std::istringstream tokens(line);
            tokens.imbue(std::locale::classic());
            std::string keyword;
            if (!(tokens >> keyword))
                continue;

            const std::string where = sourceName + ":" + std::to_string(lineNumber) + ": ";
            const int expected = keyword == "bounds" ? 6 : keyword == "box" ? 8 : keyword == "spawn" ? 4 : -1;
            if (expected < 0)
            {
                errors->push_back(where + "unknown keyword '" + keyword + "'");
                continue;
            }
            float v[8] = {};
            int count = 0;
            std::string token;
            bool numbersOk = true;
            while (tokens >> token)
            {
                std::istringstream number(token);
                number.imbue(std::locale::classic());
                float value = 0.0f;
                char extra = 0;
                if (count >= expected || !(number >> value) || (number >> extra) || !std::isfinite(value))
                {
                    numbersOk = false;
                    break;
                }
                v[count++] = value;
            }
            if (!numbersOk || count != expected)
            {
                errors->push_back(where + "'" + keyword + "' needs " + std::to_string(expected) + " numbers");
                continue;
            }

            if (keyword == "bounds")
            {
                if (hasBounds)
                    errors->push_back(where + "more than one 'bounds' line");
                else if (!(v[0] < v[3] && v[1] < v[4] && v[2] < v[5]))
                    errors->push_back(where + "bounds min must be below max on every axis");
                result.boundsMin = { v[0], v[1], v[2] };
                result.boundsMax = { v[3], v[4], v[5] };
                hasBounds = true;
            }
            else if (keyword == "box")
            {
                if (!(v[3] > 0.0f && v[4] > 0.0f && v[5] > 0.0f))
                {
                    errors->push_back(where + "box size must be positive");
                    continue;
                }
                MapBox box;
                box.centre = { v[0], v[1], v[2] };
                box.size = { v[3], v[4], v[5] };
                box.yawDeg = v[6];
                box.pitchDeg = v[7];
                box.rotation = Rotation::FromYawPitch(v[6], v[7]);
                result.boxes.push_back(box);
            }
            else
            {
                MapSpawn spawn;
                spawn.position = { v[0], v[1], v[2] };
                spawn.yawDeg = v[3];
                result.spawns.push_back(spawn);
            }
        }

        if (!hasBounds)
            errors->push_back(sourceName + ": no 'bounds' line");
        if (result.spawns.empty())
            errors->push_back(sourceName + ": no 'spawn' line");
        if (hasBounds)
            for (std::size_t i = 0; i < result.spawns.size(); ++i)
            {
                const Float3 p = result.spawns[i].position;
                if (!result.InsideForPose(p) || p.y < result.boundsMin.y)
                    errors->push_back(sourceName + ": spawn " + std::to_string(i + 1) + " is outside the bounds");
            }

        if (errors->size() != errorsBefore)
            return false;
        *map = result;
        return true;
    }

    bool LoadMapFile(const std::wstring& path, const std::string& sourceName, MapData* map,
                     std::vector<std::string>* errors)
    {
        std::ifstream in(path.c_str());
        if (!in)
        {
            errors->push_back(sourceName + ": cannot open");
            return false;
        }
        return ParseMap(in, sourceName, map, errors);
    }
}
