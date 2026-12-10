/*
 *
 * Copyright (c) 2026 Palace3D
 * Extensions for 3MF import/export
 *
 * Based on SideFX HDK samples:
 *
 * Copyright (c) 2025
 *	Side Effects Software Inc.  All rights reserved.
 *
 * Redistribution and use of Houdini Development Kit samples in source and
 * binary forms, with or without modification, are permitted provided that the
 * following conditions are met:
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. The name of Side Effects Software may not be used to endorse or
 *    promote products derived from this software without specific prior
 *    written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY SIDE EFFECTS SOFTWARE `AS IS' AND ANY EXPRESS
 * OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN
 * NO EVENT SHALL SIDE EFFECTS SOFTWARE BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA,
 * OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE,
 * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 *----------------------------------------------------------------------------
 * The Save3mf SOP.  This SOP saves a geometry to the filesystem in the 3mf format.
 * We try to adhere to The 3mf Core Specification and most of the 3mf Materials
 * Specification: https://github.com/3mfconsortium
 * Volumes are written with the 3mf Volumetric Extension (level sets, color, properties, material mixtures):
 * https://github.com/3MFConsortium/spec_volumetric
 */


#ifndef __SOP_Save3mf_h__
#define __SOP_Save3mf_h__

#include <string.h>
#include <stdbool.h>
#include <unordered_map>
#include <map>
#include <vector>
#include <string>
#include <array>
#include <chrono>
#include <atomic>
#include <iostream>
#include <SOP/SOP_Node.h>
#include <GU/GU_DetailHandle.h>
#include <UT/UT_Matrix4.h>
#include <UT/UT_Vector3.h>

//
// Utility function for logging debug info
//
inline void
logme(std::string msg, bool writeStatus) {
    // logs to stdout/clog
    if (writeStatus) {
        std::clog << msg << std::endl; // We're debugging, so use endl to flush the buffer.
    }
    return;
}

// Utility for debug statements
#define LOG_DEBUG(condition, message_expression) \
do { \
    if (condition) { \
        std::stringstream ss; \
        ss << "[" << __FUNCTION__ << ":" << __LINE__ << "] " \
           << message_expression; \
        logme(ss.str(), true); \
    } \
} while (0)

namespace HDK_Sample {
/// Save a geometry to the filesystem in 3mf format
class SOP_Save3mf : public SOP_Node
{
public:

    SOP_Save3mf(OP_Network *net, const char *name, OP_Operator *op);
    ~SOP_Save3mf() override;

    // Error codes
    enum class ErrorCode {
        SUCCESS = 0,    // all is okay
        FILE_FAILURE,   // something went wrong with opening the folder, or writing to a file
        ZIP_FAILURE,    // some kind of zip problem
        BAD_GEO         // some kind of problem with the input geometry
    };

    // Types of color we might have
    enum class ColorTypes {
        NONE = 0,
        VERTEX,
        POINT,
        PRIM,
        DETAIL
    };

    // Types of textures we might have
    enum class TextureTypes {
        NONE = 0,
        BASECOLOR,
        FILE
    };

    static PRM_Template myTemplateList[];
    static OP_Node*     myConstructor(OP_Network*, const char *, OP_Operator *);

protected:
    /// Method to cook geometry for the SOP
    OP_ERROR            cookMySop(OP_Context &context) override;

private:
    // For the default transform.
    //static constexpr std::array<float, 12>  TRANSFORM_TRIVIAL = "{1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0}";
    std::string         TRANSFORM_TRIVIAL = "1 0 0 0 1 0 0 0 1 0 0 0";
    // Where to start the counter for resourceId
    static constexpr int    INITIAL_ID = 4;
    // Version of this exporter, written into the 3mf file's Application metadata.
    // 3.0: original
    // 3.1: colors are written as sRGB if the "Convert sRGB" toggle is on (and it is by default)
    // 3.2: optionally several objects, split by a primitive attribute ("Split into Objects"); object ids come
    //      from that attribute; mesh names come from the mesh_name primitive attribute instead of the out_mesh
    //      detail attribute; optionally packed primitives as instances ("Write Packed Primitives as Instances")
    // 3.3: Copyright, LicenseTerms, Rating and CreationDate metadata (parameters or out_* detail attributes);
    //      ModificationDate in ISO 8601 form (e.g. 2026-11-29T17:14:05-08:00); objects without a name get no
    //      name attribute; Mesh Name and File Name defaults changed (empty, and $HIP/my-model.3mf)
    // 3.4: base materials from a string primitive attribute (Material Attribute, by default base_material), with
    //      display colors from base_displaycolor: one <basematerials> group; an object's most common material as
    //      its pid/pindex; triangles with a color of their own as multiproperties (material, then colorgroup)
    // 4.0: volumes (VDB or Houdini volumes) named in the Volumes list written with the 3mf Volumetric Extension:
    //      signed distance volumes as level set objects, color volumes as volumetric color of meshes and level
    //      sets, volumes as properties (<v:property>, scalar or vector) and as material mixtures (<v:composite> of base materials),
    //      one <v:volumedata> per object combining them, with their voxels as PNG image stacks under /3D/volumetric/;
    //      a mesh with volume data and no surface color of its own gets no pid, so no default color covers its surface;
    //      includes 3.4's base materials
    // 4.1: layers from attributes (layers, layer<k>_Cd, layer<k>_alpha, layer<k>_texture, layer<k>_uv): a stack of a
    //      color and textures, over a base material or not, as multiproperties, or a single layer's group; colors
    //      with alpha as #RRGGBBAA; a base material with a file texture (a texture layer over the material) instead
    //      of an error; texture coordinates with six decimals instead of three; an unused Cd colorgroup is left
    //      out with or without base materials
    static constexpr const char*    EXPORTER_VERSION = "4.1";
    // Color for default object-level property, unless discovered otherwise
    static constexpr std::array<int, 3>    DEFAULT_COLOR = {0xff, 0xff, 0xff};

    // If parameters change then the SOP recooks, so these don't need to be in callback data
    bool                FLIP(fpreal t) { return evalInt("flip", 0, t); }
    bool                OVERRIDE(fpreal t) { return evalInt("usedShaderOverride", 0, t); }
    bool                CONVERTSRGB(fpreal t) { return evalInt("convertSRGB", 0, t); }
    void                MESH(std::string& my_mesh, fpreal t)      { UT_StringHolder result; evalString(result, "mesh", 0, t); my_mesh = result.toStdString(); return;}
    void                FILENAME(std::string& my_file, fpreal t)    { UT_StringHolder result; evalString(result, "filename", 0, t); my_file = result.toStdString(); return;}
    void                TITLE(std::string& my_title, fpreal t)   { UT_StringHolder result; evalString(result, "title", 0, t); my_title = result.toStdString(); return;}
    void                DESCRIPTION(std::string& my_description, fpreal t) { UT_StringHolder result; evalString(result, "description", 0, t); my_description = result.toStdString(); return;}
    void                DESIGNER(std::string& my_designer, fpreal t)    { UT_StringHolder result; evalString(result, "designer", 0, t); my_designer = result.toStdString(); return;}
    void                COPYRIGHT(std::string& my_copyright, fpreal t)  { UT_StringHolder result; evalString(result, "copyright", 0, t); my_copyright = result.toStdString(); return;}
    void                LICENSETERMS(std::string& my_terms, fpreal t)   { UT_StringHolder result; evalString(result, "licenseterms", 0, t); my_terms = result.toStdString(); return;}
    void                RATING(std::string& my_rating, fpreal t)        { UT_StringHolder result; evalString(result, "rating", 0, t); my_rating = result.toStdString(); return;}
    void                CREATIONDATE(std::string& my_date, fpreal t)    { UT_StringHolder result; evalString(result, "creationdate", 0, t); my_date = result.toStdString(); return;}
    bool                DEBUG(fpreal t) { return evalInt("debug", 0, t); }
    bool                TIMER(fpreal t) { return evalInt("timer", 0, t); }
    bool                DEBUGFILES(fpreal t) { return evalInt("debugfiles", 0, t); }
    bool                SPLITOBJECTS(fpreal t) { return evalInt("splitObjects", 0, t); }
    bool                ALLOWPACKED(fpreal t) { return evalInt("allowPacked", 0, t); }
    void                OBJECTATTRIB(std::string& my_attrib, fpreal t) { UT_StringHolder result; evalString(result, "objectAttrib", 0, t); my_attrib = result.toStdString(); return;}
    int                 VOLUMEBITDEPTH(fpreal t) { return evalInt("volumeBitDepth", 0, t) == 0 ? 8 : 16; }
    fpreal              DISTANCERANGE(fpreal t) { return evalFloat("distanceRange", 0, t); }
    bool                REQUIREVOLUMETRIC(fpreal t) { return evalInt("requireVolumetric", 0, t); }
    void                MATERIALATTRIB(std::string& my_attrib, fpreal t) { UT_StringHolder result; evalString(result, "materialAttrib", 0, t); my_attrib = result.toStdString(); return;}
    std::string         filename;
    std::string         mesh;
    bool                flip = true;
    bool                usedShaderOverride = false;
    bool                convertSRGB = true;
    bool                debug = false;
    bool                timer = false;
    bool                debugfiles = false;
    std::string         title;
    std::string         description;
    std::string         designer;
    std::string         copyright;
    std::string         licenseterms;
    std::string         rating;
    std::string         creationdate;
    bool                splitObjects = false;
    std::string         objectAttrib;
    bool                allowPacked = false;
    // The Volumes list: which volumes to write, and as what. The values are the Role menu's entries, in order.
    enum class VolumeRole { LEVELSET = 0, COLOR = 1, PROPERTY = 2, MATERIAL = 3 };
    struct VolumeEntry {
        std::string     pattern;    // names to match, as for namePatternMatch()
        VolumeRole      role = VolumeRole::LEVELSET;
        // Property: its name (an XML name, optionally with a prefix: p3d:conductivity), the namespace URI it's defined
        // in, and whether it's required. An empty name or namespace is taken from the volume (its name, its property_namespace attribute).
        std::string     propertyName;
        std::string     propertyNamespace;
        bool            propertyRequired = true;
        // Material: the base material's name and display color (linear, as Houdini colors are). An empty name means
        // both come from the volume (its base_material and base_displaycolor attributes, or else its name).
        std::string     baseName;
        UT_Vector3      displayColor = UT_Vector3(0.5f, 0.5f, 0.5f);
    };
    std::vector<VolumeEntry>    volumeEntries;
    void                gatherVolumeEntries(fpreal t);
    int                 volumeBitDepth = 16;    // 8 or 16 bits per voxel in the PNG image stacks
    fpreal              distanceRange = 0.0;    // 0: the volume's own range of values; otherwise +/- this
    bool                requireVolumetric = false;  // mark the Volumetric Extension required for any volume data
    std::string         materialAttrib;

    // Errors and warnings from the last save, put back on the node on each cook that doesn't save
    std::vector<std::string>    lastSaveErrors;
    std::vector<std::string>    lastSaveWarnings;
    std::string         messagePrefix();    // "Save3mf /obj/geo1/hdk_save3mf1: ", for console messages
    void                saveError(const std::string& message);
    void                saveWarning(const std::string& message);
    void                showLastSaveMessages();

    // Set true in save so when cookMySop is forced to run it know it needs to save the geometry
    std::atomic<bool>   saveGeometry;    // Initialized to false in the class constructor's initialization list

    // A struct to hold the mapping from disk file to archive path
    struct FileEntry {
        std::string     source_path;
        std::string     archive_path;
    };

    // One 3mf object when splitting by attribute: its name, the primitives (offsets) in it, and the id to
    // write it with (0 = take the next free resource id)
    struct ObjectPart {
        std::string             name;
        std::vector<GA_Offset>  prims;
        int                     fileId = 0;
    };

    // Write Packed Primitives as Instances: a packed primitive placing a packed geometry (index into the list of distinct
    // geometries) with its full transform
    struct PackedPlacement {
        size_t                  geo = 0;
        UT_Matrix4D             xform;
    };

    // A distinct packed geometry (all instances share one): its own primitives (in the combined detail), the
    // packed primitives inside it, its id and name from its attributes, and the ids it was written with
    struct PackedGeo {
        std::vector<GA_Offset>          prims;
        std::vector<PackedPlacement>    children;
        int                             fileId = 0;     // from the Object Attribute; 0 = automatic
        std::string                     name;
        int                             meshObjId = 0;  // object for its own primitives
        int                             objId = 0;      // object that placements refer to
        bool                            written = false;
    };

    // Keeps packed geometries alive during a save, since they're told apart by address
    std::vector<GU_ConstDetailHandle>   packedHandles;

    // A signed distance volume of the input written as a level set object (3mf Volumetric Extension): the volume
    // primitive, its name attribute, and the object's id (0 = automatic) and name
    struct LevelSetPart {
        GA_Offset               prim = GA_INVALID_OFFSET;
        std::string             volumeName;
        int                     fileId = 0;
        std::string             name;
    };

    // A volume of the input written as volume data of objects (3mf Volumetric Extension): a color (one vector
    // VDB, or three scalar volumes name.x, .y and .z, or .r, .g and .b), a property (one scalar volume, or a vector
    // property made like a color) or a material's mixing contribution (one scalar volume). fileId is the object id
    // it applies to (0 = every object that has none of its own). Once its image stack is written
    // (writeFieldVolume()), functionId, transform and minFeatureSize say how a <v:color>, <v:property> or
    // <v:materialmapping> refers to it.
    struct FieldPart {
        VolumeRole              role = VolumeRole::COLOR;
        std::vector<GA_Offset>  prims;
        std::string             volumeName;
        int                     fileId = 0;
        // Property: a vector (three values per voxel, written as an RGB stack read through channel "color") rather
        // than a scalar
        bool                    vector = false;
        // Property: its name without a prefix, the prefix asked for (empty: one is chosen), and its namespace URI
        std::string             propertyName;
        std::string             propertyPrefix;
        std::string             propertyNamespace;
        bool                    propertyRequired = true;
        // Material
        std::string             baseName;
        UT_Vector3              displayColor = UT_Vector3(0.5f, 0.5f, 0.5f);
        // Set by writeFieldVolume()
        int                     functionId = 0;
        std::string             transform;
        double                  minFeatureSize = 0.0;
        bool                    used = false;
    };
    std::vector<FieldPart>      fieldParts;
    // Volume data already written, by the field parts it combines (see volumeDataFor()), so objects with the same
    // combination share one <v:volumedata>
    std::map<std::vector<size_t>, int>  volumeDataIds;
    // Property namespace URI -> the prefix it's declared with on <model>
    std::map<std::string, std::string>  propertyPrefixes;
    int                         volumeDataFor(int objId);

    // Image sheets (PNG files) written for level sets and colors during this save, as paths inside the package without the
    // leading slash (e.g. "3D/volumetric/surface_5/sheet0000.png"). The files themselves are in tmpDir.
    std::vector<std::string>    volumeSheets;

    // Temp folder the package's files are put together in before they're zipped, ending in a slash
    std::string                 tmpDir;

    // A struct to hold base color texture info for a prim
    struct BaseColorInfo {
        int                     index;  // index into color group for this prim
        std::array<float, 3>    color;  // color for this prim

    };
    
    // The colors in a colorgroup
    struct ColorGroup {
        std::unordered_map<std::string, int> colorIndex; // color -> index, for fast lookup
        std::unordered_map<int, std::array<int, 3>> colorIndices; // Record the color index per prim/point/vertex
    };
    
    int getOrAddColor(ColorGroup& group, const std::string& color, int primNum, int vertexSlot, bool& isNew);
    int getColorIndex(ColorGroup& group, int primIndex, int localVert);

    // Timestamp for the beginning  of the save operation.
    std::chrono::time_point<std::chrono::high_resolution_clock>   start;

    // Timestamp string for filename uniqueness, 3mf header info, etc.
    std::string     timeString;

    // Bumped up by one for each new 3mf resource in the file
    int             resourceId = INITIAL_ID; //MUST be > 1 so we can be use a lesser value for our object id

    // ID for the single object we'll be writing out. If we later decide to allow multiple
    // objects for the mesh, we'll have to change this mechanism.
    int             objectId = INITIAL_ID - 1;
    // resourceId for a color group (since resourceId gets incremented for other things)
    int             colorgroupId = -1;

    // A color group for primitives having color-based texture, not file-based
    int             primColorTextureGroupId = -1;

    // Whether the model has file-based texture, at least someplace
    bool            hasFileTexture = false;

    // Type of color on the model
    ColorTypes      colorType = ColorTypes::NONE;

    // What to use for the default color on the model. Not sure I have to do this.
    int             defaultColorResource = -1;
    // Whether any object or triangle refers to the default white color group (defaultColor()). Unused (every mesh
    // has volume data and no color), it's left out of the file, so a reader doesn't take the file for one with
    // colors.
    bool            defaultColorUsed = false;

    // Whether anything refers to the colorgroup colorgroupId (saveColors()). With base materials, a triangle whose Cd
    // is its material's display color is written with the material alone, so the colorgroup can end up unused (a
    // file read with Read3mf and saved back); then it's left out of the file.
    bool            colorgroupUsed = false;

    // The material resources, each written into a string of its own as it's gathered, and put into modelOutput at
    // materialPos (just after <resources>) once the meshes are written, when it's known which are used (buildModel()):
    std::string     textureOutput;          // <m:texture2d>s and <m:texture2dgroup>s (saveTextures())
    std::string     baseColorGroupOutput;   // the colorgroup of shaders' base colors, primColorTextureGroupId
    std::string     colorgroupOutput;       // the colorgroup of Cd, colorgroupId (saveColors())
    std::string     layerTextureOutput;     // <m:texture2dgroup>s of texture layers (saveLayers())
    std::string     layerColorOutput;       // the colorgroup of color layers, layerColorGroupId (saveLayers())
    std::string     baseMaterialOutput;     // <basematerials> (saveBaseMaterials())
    std::string     multiOutput;            // <m:multiproperties> (saveMultiproperties())
    std::string     defaultColorOutput;     // the default white color group (defaultColor())
    size_t          materialPos = std::string::npos;

    // Base materials (see saveBaseMaterials()): each distinct name of the Material Attribute, with its display
    // color as written (sRGB hex), in the order they first appear, as one <basematerials> group.
    struct BaseMaterial {
        std::string     name;
        std::string     color;
    };
    std::vector<BaseMaterial>   baseMaterials;
    int                         baseGroupId = -1;
    // By primitive index: the index of the primitive's base material in baseMaterials, or -1 for none
    std::vector<int>            primBase;
    // Every primitive has a base material, so no default color group is needed
    bool                        allPrimsHaveBase = false;
    // Layers from the layers attributes (saveLayers()), by primitive index: each layer's group (the colorgroup of
    // color layers, or a texture2dgroup), bottom to top, and its index into that group at each of the triangle's
    // vertices, in the primitive's own vertex order
    struct LayerStack {
        std::vector<int>                    groups;
        std::vector<std::array<int, 3>>     indices;
    };
    std::unordered_map<int, LayerStack>     primLayers;
    int                                     layerColorGroupId = -1;
    // Multiproperties for stacks: triangles with layers, and triangles with a base material and something over it.
    // One group per distinct stack: whether it starts with the base materials group, and layerGroups, the
    // colorgroups and texture2dgroups of its layers, bottom to top. Each entry (the base index if there is one, then
    // one index per layer) is held once.
    struct MultiGroup {
        int                                 id = -1;
        bool                                hasBase = true;
        std::vector<int>                    layerGroups;
        std::map<std::vector<int>, int>     index;
        std::vector<std::vector<int>>       entries;
    };
    std::vector<MultiGroup>     multiGroups;
    // By primitive index: what a triangle with a stack refers to (a multiproperties group, or for a single layer
    // without a material, that layer's group), and its index for each of the three vertices (in the primitive's own
    // vertex order)
    std::unordered_map<int, std::array<int, 4>> primMulti;

    // In order of prim number, which texture (resourceId) does this prim have? -1 means none.
    std::vector<int>    primTexts;

    // Which texture group does this prim use?
    std::unordered_map<int, int>    primTextGroup;

    // Keys are texture paths, values are the resourceId for the texture
    std::unordered_map<std::string, int>    primTextDict;

    // Keys are the texture base names, values the number of times seen before
    std::unordered_map<std::string, int>    primTextBaseDict;

    // Keys are texture paths, values are rewritten ones that will be unique
    std::unordered_map<std::string, std::string>    primTextRewriteDict;

    // Keys are prim number, values are the colors for base textures that are color-based not file-based
    std::unordered_map<int, BaseColorInfo>  primColorDict;
    
    // Keys are the colorgroup ID, values are the colors in the colorgroup in the hex string format used in the 3mf file
    std::unordered_map<int, ColorGroup> colorsByGroup;

    // Texture coordinate indices into texture groups for each prim with texture
    std::unordered_map<int, std::array<int, 3>>     primTextCoords;

    // A list of the files to put in the archive. We create them in /tmp and then archive them.
    std::vector<FileEntry>  files_to_add;

    // The string that will be written to the model file. It is the text of the 3mf model.
    std::string         modelOutput;

    // Time from the context
    fpreal              t;

    // The locked geometry from our input node -- what we want to save
    const GU_Detail *input_gdb = nullptr;

    static int              save(void *data, int index, fpreal t, const PRM_Template *tplate);
    void                    writeHeader(bool material_ext = false, bool boolean_ext = false, bool production_ext = false,
                                bool volumetric_ext = false, bool volumetric_required = false);
    SOP_Save3mf::ErrorCode  gatherVolumes(const GU_Detail* gdp, std::vector<LevelSetPart>& levelsets,
                                std::vector<GA_Offset>& volumePrims);
    SOP_Save3mf::ErrorCode  writeLevelSet(const GU_Detail* gdp, const LevelSetPart& part, int& objId);
    SOP_Save3mf::ErrorCode  writeFieldVolume(const GU_Detail* gdp, FieldPart& part);
    void                    writeImageStack(int imageId, const std::string& name, const int count[3],
                                const std::vector<std::string>& sheets);
    SOP_Save3mf::ErrorCode  buildModel(const GU_Detail* gdp);
    SOP_Save3mf::ErrorCode  write3mfItem(const GU_Detail* gdp, int objectId);
    SOP_Save3mf::ErrorCode  write3mfObjectMesh(const GU_Detail* gdp, int objId, const std::string& objName,
                                const std::vector<GA_Offset>* prims, const UT_Matrix4D* xform = nullptr,
                                bool volumeData = false);
    SOP_Save3mf::ErrorCode  checkPrimitives(const GU_Detail* gdp, const std::string& where);
    SOP_Save3mf::ErrorCode  gatherObjects(const GU_Detail* gdp, const std::vector<GA_Offset>& prims,
                                std::vector<ObjectPart>& parts);
    std::string             singleObjectName(const GU_Detail* gdp, const std::vector<GA_Offset>& prims,
                                const std::string& where);
    SOP_Save3mf::ErrorCode  checkObjectIds(const GU_Detail* gdp, const std::vector<GA_Offset>& prims,
                                const std::string& where);
    int                     singleObjectId(const GU_Detail* gdp, const std::vector<GA_Offset>& prims,
                                const std::string& where);
    void                    writeItem(int objId, const std::string& xform);
    SOP_Save3mf::ErrorCode  gatherPacked(const GU_Detail* input, GU_Detail& work, std::vector<GA_Offset>& topPrims,
                                std::vector<ObjectPart>& topParts, int& topId, std::string& topName,
                                std::vector<PackedGeo>& geos, std::vector<PackedPlacement>& placements);
    SOP_Save3mf::ErrorCode  writePackedGeo(const GU_Detail* work, std::vector<PackedGeo>& geos, size_t i);
    SOP_Save3mf::ErrorCode  writeMirrored(const GU_Detail* work, std::vector<PackedGeo>& geos,
                                const PackedPlacement& placement, int& bakedId);
    void                    warnMeshNameIgnored();
    SOP_Save3mf::ErrorCode  saveColors(const GU_Detail* gdp);
    void                    defaultColor(const GU_Detail* gdp);
    SOP_Save3mf::ErrorCode  saveTextures(const GU_Detail* gdp);
    SOP_Save3mf::ErrorCode  saveLayers(const GU_Detail* gdp);
    SOP_Save3mf::ErrorCode  saveBaseMaterials(const GU_Detail* gdp);
    SOP_Save3mf::ErrorCode  saveMultiproperties(const GU_Detail* gdp);
    SOP_Save3mf::ErrorCode  addTexture(const std::string& path, int& textureId);
    SOP_Save3mf::ErrorCode  doOutput();
    SOP_Save3mf::ErrorCode  save3mfArchive(const std::vector<SOP_Save3mf::FileEntry>& files_to_add);
    SOP_Save3mf::ErrorCode  clearData();
};
} // End HDK_Sample namespace

#endif
