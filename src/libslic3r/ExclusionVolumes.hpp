#ifndef slic3r_ExclusionVolumes_hpp_
#define slic3r_ExclusionVolumes_hpp_

// Ginger: zone escluse del volume di stampa.
//
// Ogni zona è un parallelepipedo allineato agli assi, in coordinate macchina (G-code),
// scritto nel profilo stampante (opzione "exclusion_volumes") come una stringa
// "xmin,ymin,zmin,xmax,ymax,zmax". Un movimento non può finire dentro una zona.
// I bordi sono fuori: un punto sulla faccia di una zona è permesso.

#include "BoundingBox.hpp"
#include "Point.hpp"

#include <string>
#include <vector>

namespace Slic3r {

using ExclusionVolumes = std::vector<BoundingBoxf3>;

// Converte le stringhe del profilo nelle zone. Restituisce false alla prima stringa non
// valida (numeri mancanti o in più, non numerici, min >= max su un asse) e, se error non
// è nullptr, ci scrive il motivo. In caso di errore out contiene le zone valide lette
// fino a quel punto.
bool parse_exclusion_volumes(const std::vector<std::string> &values, ExclusionVolumes &out, std::string *error = nullptr);

// Come sopra, ma ignora le stringhe non valide (la validazione la fa Print::validate()).
ExclusionVolumes parse_exclusion_volumes(const std::vector<std::string> &values);

// Indice della prima zona che contiene il punto strettamente (bordi esclusi), -1 se
// nessuna.
int find_exclusion_volume(const ExclusionVolumes &volumes, const Vec3d &point);

// true se il punto è strettamente dentro la zona.
bool exclusion_volume_contains(const BoundingBoxf3 &volume, const Vec3d &point);

// true se il box e la zona si sovrappongono con volume non nullo (toccarsi sulle facce
// non conta).
bool exclusion_volume_intersects(const BoundingBoxf3 &volume, const BoundingBoxf3 &box);

} // namespace Slic3r

#endif // slic3r_ExclusionVolumes_hpp_
