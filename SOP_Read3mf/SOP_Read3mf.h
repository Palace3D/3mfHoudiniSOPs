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
 * The Read3mf SOP.  This SOP reads in a geometry from the filesystem in the 3mf format.
 * We try to adhere to The 3mf Core Specification and most of the 3mf Materials
 * Specification: https://github.com/3mfconsortium
 * Level sets, volumetric color, properties and material mixtures of the 3mf Volumetric Extension come in as
 * Houdini volumes:
 * https://github.com/3MFConsortium/spec_volumetric
 */


#ifndef __SOP_Read3mf_h__
#define __SOP_Read3mf_h__

#include <string.h>
#include <stdbool.h>
#include <string>
#include <vector>
#include <array>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <memory>
#include <chrono>
#include <sstream>
#include <iostream>
#include <SOP/SOP_Node.h>
#include <GEO/GEO_PrimVolume.h>
#include "tinyxml2.h"
#include <atomic>
#include <UT/UT_Vector.h>
#include <UT/UT_Array.h>
#include <UT/UT_Map.h>
#include <UT/UT_Hash.h>
#include <SYS/SYS_Math.h> // For SYShashCombine if HashUtils isn't found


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

    // Types of group a multiproperty layer could be
    enum class MultiType {
        COLOR = 0,  // color group
        BASE,       // base material group
        TEXTURE,    // texture group
        UNSUPPORTED // resource type we don't parse (e.g. compositematerials)
    };

    // Quadtuple of possible attribute handles we might need per layer
    struct AttrQuad {
        GA_RWHandleV3 Cd_h;
        GA_RWHandleF alpha_h;
        GA_RWHandleV2 UV_h;
        GA_RWHandleS texture_h;
    };

    // Overload of operator << so I can print the attribute handle validity easily
    inline std::ostream& operator<<(std::ostream& os, const HDK_Sample::AttrQuad& data) {
        os << "(Cd_h: " << (data.Cd_h.isValid() ? "yes " : "no, ")
           << "alpha_h: " << (data.alpha_h.isValid() ? "yes " : "no, ")
           << "UV_h: " << (data.UV_h.isValid() ? "yes " : "no")
           << "texture_h: " << (data.texture_h.isValid() ? "yes" : "no")
           << ")";
        
        return os;
    }

    // Information for each group of multi-properties
    struct MultiData {
        int id; // resource group id
        std::vector<int> multiPids; // list of resource ids for colorgroups, texture2dgroups, etc. for the different layers
        std::vector<MultiType> multiTypes; // list of what type each layer is for (color, base, texture)
        std::vector<std::vector<int>> multiPindices; // pindices into each layer group
        std::vector<UT_StringHolder> multiShaders; // list of shader nodes one per layer
        std::vector<AttrQuad> attrHandles; // Attribute handles -- we'll need at least one of them per layer
        UT_StringHolder lastShader; // Path to the shader for the last layer -- the one we'll use for the material
        UT_StringHolder opaqueTexturePath; // If we have to turn alpha to 1 on a texture and rewrite it
    };

    // Overload of operator << so I can print maps with MultiData in them
    inline std::ostream& operator<<(std::ostream& os, const HDK_Sample::MultiData& data) {
        os << "ID: " << data.id;

        // Print multiPids
        os << ", Pids: [";
        for (size_t i = 0; i < data.multiPids.size(); ++i) {
            os << data.multiPids[i] << (i == data.multiPids.size() - 1 ? "" : ", ");
        }
        os << "]";

        // Print layer group type
        os << ", Types: [";
        for (size_t i = 0; i < data.multiTypes.size(); ++i) {
            switch(data.multiTypes[i]) {
            case MultiType::COLOR:   os << "color"; break;
            case MultiType::BASE:    os << "base"; break;
            case MultiType::TEXTURE: os << "texture"; break;
            default:                 os << "UNKNOWN"; break;
        }
            os << (i == data.multiTypes.size() - 1 ? "" : ", ");
            //os << data.multiTypes[i] << (i == data.multiTypes.size() - 1 ? "" : ", ");
        }
        os << "]";

        // Print multiPindices (Vector of Vectors)
        os << ", Pindices: [";
        for (size_t i = 0; i < data.multiPindices.size(); ++i) {
            os << "(";
            for (size_t j = 0; j < data.multiPindices[i].size(); ++j) {
                os << data.multiPindices[i][j] << (j == data.multiPindices[i].size() - 1 ? "" : " ");
            }
            os << ")" << (i == data.multiPindices.size() - 1 ? "" : ", ");
        }
        os << "]";

        // Print attribute handle validity
        os << ", Attr Handle Validity: [";
        for (size_t i = 0; i < data.attrHandles.size(); ++i) {
            os << data.attrHandles[i];
        }
        os << "]";

        // Print multiShaders (UT_String needs .buffer() or .toStdString())
        os << ", Shaders: [";
        for (size_t i = 0; i < data.multiShaders.size(); ++i) {
            os << data.multiShaders[i].buffer() << (i == data.multiShaders.size() - 1 ? "" : ", ");
        }
        os << "]";

        // Print opaque texture path
        os << ", Opaque Texture Path: [";
        os << data.opaqueTexturePath;
        os << "]";

        os << ", Last: " << data.lastShader;
        
        return os;
    }

    // A representation of a color useful for Houdini
    struct PixelColor {
        UT_Vector3 rgb; // In floats from 0.0 to 1.0
        float a; // alpha from 0.0 to 1.0
    };

    // Overload of operator << so I can print Houdini colors easily
    inline std::ostream& operator<<(std::ostream& os, const HDK_Sample::PixelColor& data) {
        os << "(R: " << data.rgb[0]
           << ", G: " << data.rgb[1]
           << ", B: " << data.rgb[2]
           << ", A: " << data.a
           << ")";
        
        return os;
    }

    // Information for each object in objectDict
    struct ObjectData {
        int id;
        PixelColor defaultColor;
        int defaultColorGroup = -1;
        int defaultPindex = -1;         // the object's pindex: its default index into defaultColorGroup
        GU_DetailHandle objGdpHandle;
        // Where the object came from, for tagging packed primitives (see Read Instances as Packed Primitives)
        std::string name;               // the object's name attribute, or empty
        std::string modelFile;          // model file inside the package, e.g. "/3D/3dmodel.model"
        int fileObjectId = -1;          // the object's id in that file
        // Read Instances as Packed Primitives: the object's components (object id and transform), in the order they appear,
        // instead of their geometry being merged into objGdpHandle.
        std::vector<std::pair<int, UT_Matrix4>> components;
        // Read Instances as Packed Primitives: what a packed primitive placing this object holds (its mesh, or one packed
        // primitive per component), made the first time it's needed and then shared by every placement.
        GU_ConstDetailHandle packedContents;
        bool packedContentsMade = false;
    };

    // Overload of operator << so I can print maps with ObjectData in them
    inline std::ostream& operator<<(std::ostream& os, const HDK_Sample::ObjectData& data) {
        os << "ID: " << data.id 
           << ", Color: " << data.defaultColor 
           << ", Group: " << data.defaultColorGroup;
        
        // For the GU_DetailHandle, we usually just want to know if it's valid
        if (data.objGdpHandle.isValid()) {
            os << ", [GdpHandle: Valid]";
        } else {
            os << ", [GdpHandle: Null/Invalid]";
        }
        
        return os;
    }

    //
    // Print vectors with << operator
    //
    template <typename T>
    inline std::ostream& operator<<(std::ostream& os, const std::vector<T>& v) {
        os << "[";
        for (size_t i = 0; i < v.size(); ++i) {
            os << v[i] << (i == v.size() - 1 ? "" : ", ");
        }
        os << "]";
        return os;
    }

    // Add this in HDK_Sample namespace so UT_Matrix4 can be printed
    inline std::ostream& operator<<(std::ostream& os, const UT_Matrix4& m) {
        os << "{Matrix4}"; // Or a full loop if you want to see the values
        return os;
    }

    // Forward declaration so class member handleTriangle() can use this in its parameters.
    struct PointKey;

    // Read a geometry from the filesystem in 3mf format
    class SOP_Read3mf : public SOP_Node
    {
    public:

        SOP_Read3mf(OP_Network *net, const char *name, OP_Operator *op);
        ~SOP_Read3mf() override;

        // Error codes
        enum class ErrorCode {
            SUCCESS = 0,    // all is okay
            FILE_FAILURE,   // something went wrong with opening the folder, or writing to a file
            ZIP_FAILURE,    // some kind of zip/unzip problem
            XML_FAILURE,    // some problem parsing the xml file
            BAD_3MF,        // Something was missing or something illegal was found in the 3mf model.
            BAD_GEO,        // some kind of problem with the input geometry
            OTHER           // Another kind of error, such as an inability to lock the geometry.
        };

        // Types of texture tiling
        enum class Tiling {
            WRAP = 0,       // the default
            MIRROR,         // mirror across u or v == 1
            CLAMP,          // streak pixel colors at u or v == 1 through rest of texture
            NONE            // like clamp, but with alpha == 0 (with some exceptons)
        };

        // Types of filters -- we don't handle these yet
        enum class Filters {
            NONE = 0,
            AUTO,
            LINEAR,
            NEAREST
        };

        static PRM_Template myTemplateList[];
        static OP_Node*     myConstructor(OP_Network*, const char *, OP_Operator *);

        static constexpr PixelColor             WHITE = { UT_Vector3(1.0, 1.0, 1.0), 1.0f };
        static constexpr PixelColor             DEFAULT_COLOR = WHITE;
        static constexpr int                DEFAULT_GROUP = -1;
        // Default Asset Folder: next to the .hip file. ($HIP is expanded when the parameter is evaluated.)
        static constexpr std::string_view   EXTRACTFOLDER_DEFAULT = "$HIP/read3mf_Assets";

    protected:
        /// Method to cook geometry for the SOP
        OP_ERROR            cookMySop(OP_Context &context) override;

    private:
        struct TextureInfo {
            std::array<float, 2> scaling;   // Scaling factors in u and v directions
            Tiling tileU;       // Tiling mode for u
            Tiling tileV;       // Tiling mode for v

            // Default constructor
            TextureInfo()
                : scaling{1.0f, 1.0f},
                tileU(Tiling::WRAP),
                tileV(Tiling::WRAP)
            {
            }
            // Parameterized constructor
            TextureInfo(float u_scale, float v_scale, Tiling u_mode, Tiling v_mode)
                : scaling{u_scale, v_scale},
                tileU(u_mode),
                tileV(v_mode)
            {
            }

            // Overload for TextureInfo
            friend std::ostream& operator<<(std::ostream& os, const TextureInfo& info) {
                os << "{Scale: [" << info.scaling[0] << ", " << info.scaling[1] 
                   << "], TileU: " << (int)info.tileU 
                   << ", TileV: " << (int)info.tileV << "}";
                return os;
            }
        };
        
        struct TextureGroupData {
            UT_StringHolder texturePath;
            UT_StringHolder opaquePath;
            // For tilestyle "none" with coordinates outside the image: a copy whose streaks are fully transparent,
            // used only where the group is a multiproperties layer above the first (where "none" means the layers
            // beneath show through). Everywhere else "none" behaves as "clamp" and uses texturePath. Empty if
            // there's no such copy.
            UT_StringHolder noneTexturePath;
            std::vector<UT_Vector2> coords;
            int originalTexId; // Useful for debugging, but not kept up-to-date in TriangleState!

            // Overload for TextureGroupData
            friend std::ostream& operator<<(std::ostream& os, const TextureGroupData& data) {
                os << "{Path: " << data.texturePath 
                   << ", Opaque Path: " << data.opaquePath
                   << ", Coords Count: " << data.coords.size() 
                   << ", OrigID: " << data.originalTexId << "}"; // Warning: not kept valid in TriangleState!
                return os;
            }
        };

        // State for cacahing information we'd like not to look up per triangle.
        struct TriangleState {
            bool caching = false;
            int pid = -1;
            int groupID = -1;
            std::vector<PixelColor>* colorArray = nullptr;    // An array of colors in a color group
            std::vector<UT_Vector2>* coordArray = nullptr;   // An array of coordinates for a texture
            UT_StringHolder* texturePath = nullptr; // Path to the texture
            std::vector<PixelColor>* basematArray = nullptr;  // An array of base material colors for a basematerial group
            std::vector<int>* multiPids = nullptr; // The pids per layer of a multiproperty
            std::vector<MultiType>* multiTypes = nullptr; // The type of each layer of a multiproperty
            std::vector<std::vector<int>>* multiPindices = nullptr; // The list of pindices for each layer (indices into colors or coordinates)
            std::vector<UT_StringHolder>* multiShaders = nullptr; // The list of shaders for each layer of a multiproperty
            std::vector<AttrQuad>* attrHandles = nullptr; // We'll need at least one attr handle per layer
            UT_StringHolder lastShader; // Full path of the last shader in the stack -- the one we'll use for the material
            std::string cachedJson = "";
            int originalTexId = -1;

            void clear() {
                caching = false;
                pid = -1;
                groupID = -1;
                colorArray = nullptr;
                coordArray = nullptr;
                texturePath = nullptr;
                basematArray = nullptr;
                multiPids = nullptr;
                multiTypes = nullptr;
                multiPindices = nullptr;
                multiShaders = nullptr;
                attrHandles = nullptr;
                originalTexId = -1;
                cachedJson.clear();
                lastShader.clear();
            }

            // Overload for TriangleState
            friend std::ostream& operator<<(std::ostream& os, const TriangleState& data) {
                os << "{Caching: " << data.caching 
                   << ", pid: " << data.pid
                   << ", groupID: " << data.groupID
                   << ", texturePath: ";

                if (data.texturePath) {
                    os << data.texturePath->buffer();
                } else {
                    os << "NULL";
                }
                os << "}";
                return os;
            }
        };

        // Dealing with node parameters
        bool                FLIP(fpreal t) { return evalInt("flip", 0, t); }
        bool                BUILD(fpreal t) { return evalInt("build", 0, t); }
        bool                GEO(fpreal t) { return evalInt("geo", 0, t); }
        bool                OVERRIDE(fpreal t) { return evalInt("overrideShader", 0, t); }
        bool                CONVERTSRGB(fpreal t) { return evalInt("convertSRGB", 0, t); }
        bool                TIMER(fpreal t) { return evalInt("timer", 0, t); }
        void                FILENAME(std::string& my_file, fpreal t)    { UT_StringHolder result; evalString(result, "filename", 0, t); my_file = result.toStdString(); return;}
        void                ASSETS(std::string& my_assets, fpreal t)   { UT_StringHolder result; evalString(result, "assets", 0, t); my_assets = result.toStdString(); return;}
        bool                DEBUG(fpreal t) { return evalInt("debug", 0, t); }
        bool                PACKINSTANCES(fpreal t) { return evalInt("packInstances", 0, t); }
        int                 MAXVOXELS(fpreal t) { return static_cast<int>(evalInt("maxVoxels", 0, t)); }
        std::string         filename;
        bool                flip = true;
        bool                overrideShader = false;
        bool                convertSRGB = true;
        bool                timer = false;
        bool                build = true;
        bool                geoOnly = false;
        bool                debug = false;
        bool                packInstances = false;
        int                 maxVoxels = 134;    // millions of voxels in one volume
        std::string         assets;

        // Set true in read so when cookMySop is forced to run it knows it needs to read in the 3mf file
        std::atomic<bool>   loadGeometry;   // Initialized to false in the class constructor's initialization list

        // Node path for utility subnet. Currently it's a full path, but I should change it to be relative to the parent
        // node in case the user moves the sop. XXXX
        UT_String       subnetPath;

        // The path to the node to use for our textures if we're using a single shader
        UT_String       shaderPath;

        // The path to the matnet for our textures or multiproperties. For the same reason as for the subnetPath,
        // I should change this to be relative to the parent node. XXXXX
        UT_String       matnetPath;

        // Timestamp for the beginning  of the read operation.
        std::chrono::time_point<std::chrono::high_resolution_clock>   start;

        // Time from the context
        fpreal          t;

        // Scale factor if the model's units aren't the usual millimeters.
        float           scale_factor = 1.0f;

        // Folder into which we unzip the 3mf contents
        std::string     extractFolder;

        // Name of the model file. This will need to be expanded if there's more than one. XXX
        std::string     theModel;

        // Name of the root model file inside the 3mf package (e.g. "3D/3dmodel.model"), as opposed to its path on
        // disk. Set in read() and cookMySop(), and used to tell references to the root file from references to
        // other files.
        std::string     rootModelPart;

        // Name of the model file whose resources are being read, with a leading slash (e.g. "/3D/3dmodel.model"),
        // for the model_file attribute.
        std::string     currentModelPart;

        // Whether the matnet and the override shader have been made during this read (see ensureMaterialNetwork())
        bool            matnetMade = false;
        bool            overrideMade = false;

	// Metadata we capture from the 3mf header which we add as detail attributes to the model.
	std::string importedTitle;
	std::string importedDescription;
	std::string importedDesigner;
	std::string importedApplication;
	std::string importedCopyright;
	std::string importedModificationDate;
	std::string importedLicenseTerms;
	std::string importedRating;
	std::string importedCreationDate;

        // True if we decoded colors from sRGB in a file written by a Save3mf older than 3.1, which never
        // encoded them, and the decode changed at least one of them. Set in parseModel(), reset in clearData(),
        // and used to keep a warning on the node.
        bool            oldSaveColorsDecoded = false;
        void            warnOldSaveColorsDecoded();

        // The 3mf extensions the file requires (its requiredextensions) that we don't support, described for
        // a warning, or empty if there are none. Set in parseModel(), reset in clearData(), and used to keep
        // a warning on the node.
        std::string     unsupportedExtensions;
        void            warnUnsupportedExtensions();

        // Warnings found while reading the file in the read() callback (e.g. a multiproperties group using the
        // multiply blend method). Reset in clearData(), and put on the node during each cook.
        std::vector<std::string>    readWarnings;
        void            addReadWarning(const std::string &message);
        // Whether a multiproperties group's second layer can be partly transparent (for the base-material warning)
        bool            secondLayerIsPartlyTransparent(tinyxml2::XMLElement* multiproperties, int secondPid);
        void            warnReadWarnings();

        // XXXXX Flags to show which kinds of resources the model uses
        bool            hasColor = false;       // Colorgroup found
        bool            hasTexture = false;     // Texture2dgroup found
        bool            hasBase = false;        // Base material found
        bool            hasMulti = false;       // Multi-properties found
        bool            hasComp = false;        // Composite material found

        // Ids of the composite materials groups in the file. We don't handle them, but knowing which ids they are
        // lets the error for a multiproperties layer that uses one say so.
        std::unordered_set<int> compositeIds;

        // key: object id, value: the object's default color and a GU_Detail for the object
        UT_Map<int, ObjectData*>                 objectDict;

        // key: colorgroup id, value: array of colors in the group. The colors are 4-value (they include alpha).
        std::unordered_map<int, std::vector<PixelColor>>   colorDict;

        // key: basematerials id, value: array of bases (colors) in the group
        std::unordered_map<int, std::vector<PixelColor>>   basematDict;

        // The base_material and base_displaycolor attributes of the object being read (made when its first triangle
        // with a base material is read), and the detail they belong to
        GU_Detail*          baseAttrGdp = nullptr;
        GA_RWHandleS        baseName_h;
        GA_RWHandleV3       baseColor_h;
        void                setBaseMaterialAttrs(tinyxml2::XMLElement* element, const int objID, GU_Detail* objGdp,
                                GA_Offset primOff);

        // key: texture2dgroup id (pid on triangles), value: the filename for this group's texture plus the uv coord array
        std::unordered_map<int, TextureGroupData>          texture2dgroupDict;

        // key: texture2dgroup id ('pid' on triangles), value: shader node path
        std::unordered_map<int, std::string>               shaderDict;
        
        // key: texture2dgroup id ('pid' on triangles), value: the opaque shader node path
        std::unordered_map<int, std::string>               opaqueShaderDict;        

        // key: id for multiproperties, value: list of texture2dgroup/colorgroup ids
        //std::unordered_map<int, std::vector<int>>         multiPids;

        // key: id for mutliproperties, value: MultiData (includes layer ids, layer pindices, and shader paths)
        std::unordered_map<int, MultiData> multiDict;

        // key: vertex ("point" in Houdini) number, value: array of (x,y,z) coordinates
        std::map<int, std::vector<float>>                   vertexDict;

        // key: texid, value: TextureInfo (scaling and tiling styles for u and v)
        std::unordered_map<int, TextureInfo>                textureModifyUVsDict;

        // key: texid of texture, value: the file path to the original texture on disk
        std::unordered_map<int, std::string>                textureFilesDict;

        // 3mf Volumetric Extension: an <image3d> (a stack of PNG images, one per sheet)
        struct Image3DData {
            std::string                 name;
            int                         rows = 0;       // rowcount: pixel rows per sheet (the v direction)
            int                         columns = 0;    // columncount: pixel columns per sheet (the u direction)
            int                         sheets = 0;     // sheetcount (the w direction)
            std::vector<std::string>    paths;          // each sheet's part name, e.g. "/3D/volumetric/a/s0.png"
        };

        // 3mf Volumetric Extension: a <functionfromimage3d>, which samples an image3d
        struct FunctionFromImageData {
            std::string     name;
            int             imageId = -1;
            double          valueOffset = 0.0;
            double          valueScale = 1.0;
            bool            nearest = false;            // filter: "nearest", or the default "linear"
            int             tile[3] = {0, 0, 0};        // tilestyle u, v, w: 0 wrap (default), 1 mirror, 2 clamp
        };

        // 3mf Volumetric Extension: where an element of a <volumedata> (a <color>, <property> or <materialmapping>)
        // takes its values from: a function, its output (channel), and the transform from object coordinates to the
        // function's (UVW)
        struct VolumeFieldRef {
            int             functionId = -1;
            std::string     channel;
            UT_Matrix4      transform;
        };

        // 3mf Volumetric Extension: a <property> of a <volumedata>
        struct VolumePropertyInfo {
            VolumeFieldRef  field;
            std::string     name;           // its local name, e.g. "conductivity"
            std::string     qualifiedName;  // as the file has it, e.g. "pr1:conductivity"
            std::string     namespaceURI;   // the namespace its prefix is declared for
            bool            required = false;
        };

        // 3mf Volumetric Extension: a <volumedata>: its <color>, its <composite> (a mix of the base materials of one
        // <basematerials>, one mapping per base, in order) and its <property> elements
        struct VolumeDataInfo {
            bool                                hasColor = false;
            VolumeFieldRef                      color;
            int                                 compositeBaseId = -1;   // -1: no composite
            std::vector<VolumeFieldRef>         materialMappings;
            std::vector<VolumePropertyInfo>     properties;
        };

        // A base material's name and display color (decoded from sRGB with Convert sRGB)
        struct BaseMaterialInfo {
            std::string     name;
            PixelColor      displayColor;
        };

        // key: resource id, value: the image3d, function or volume data
        std::unordered_map<int, Image3DData>            image3dDict;
        std::unordered_map<int, FunctionFromImageData>  functionDict;
        std::unordered_map<int, VolumeDataInfo>         volumeDataDict;
        // key: basematerials id, value: its bases' names and display colors. Read in the geometry pass, whatever
        // Only Geometry says, for volumetric composites and for the base_material and base_displaycolor attributes
        // of triangles with a base material (basematDict holds the colors, for Cd in the surface pass).
        std::unordered_map<int, std::vector<BaseMaterialInfo>>  baseMaterialDict;

        // The build items in the order the file lists them: the object each places, and its transform
        std::vector<std::pair<int, UT_Matrix4>>  buildItems;

        // Ids of the objects used as a component of another object. Without build instructions, only objects not
        // in here are placed, so a component's geometry isn't placed both on its own and inside what uses it.
        std::unordered_set<int>                  componentIds;

        void                        matnetOverrideSetup();
        void                        matnetSetup();
        void                        ensureMaterialNetwork();
        void                        noteDecorFeatures(tinyxml2::XMLDocument *doc);
        void                        readError(const std::string &message);
        GU_ConstDetailHandle        packedContentsFor(int objectID, int depth, std::string &error);
        SOP_Read3mf::ErrorCode      processReferencedModels(tinyxml2::XMLElement *root,
            const std::function<SOP_Read3mf::ErrorCode(tinyxml2::XMLElement *)> &handleModel);
        static int                  read(void *data, int index, fpreal t, const PRM_Template *tplate);
        // SOP_Read3mf::ErrorCode   read3mf_archive(const std::vector<SOP_Read3mf::FileEntry>& files_to_add);
        SOP_Read3mf::ErrorCode      handleShaders();
        SOP_Read3mf::ErrorCode      getModelFile(std::string rels_path, std::string& model_file);
        SOP_Read3mf::ErrorCode      parseModelForSubnet(std::string the_model);
        SOP_Read3mf::ErrorCode      parseModel(std::string the_model);
        SOP_Read3mf::ErrorCode      handleResourcesForSubnet(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleResources(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleColorgroup(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleColor(tinyxml2::XMLElement* element, PixelColor& color);
        SOP_Read3mf::ErrorCode      handleMultiproperties(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleBasematerials(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleBase(tinyxml2::XMLElement* element, PixelColor& color);
        SOP_Read3mf::ErrorCode      handleTexture2d(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleTexture2dgroup(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      clampTexture(const int texid, const int groupId, std::string texturePathFs,
            bool redoU, bool redoV, float maxU, float maxV, float minU, float minV, std::string& usePath,
            std::array<float, 2>& scaleOut, std::array<float, 2>& offsetOut,
            bool noneU, bool noneV, std::string& noneUsePath);  
        SOP_Read3mf::ErrorCode      getTexCoord(tinyxml2::XMLElement* element, float& u, float &v);
        SOP_Read3mf::ErrorCode      handleTiling(int id, std::string path, Tiling tilestyleU, Tiling tilestyleV,
            std::string& usePath);
        SOP_Read3mf::ErrorCode      handleBuild(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleComponents(tinyxml2::XMLElement* element, int parentID);
        SOP_Read3mf::ErrorCode      handleObject(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleMesh(tinyxml2::XMLElement* element, int& numVertices, int& numTriangles, const int objID);
        SOP_Read3mf::ErrorCode      handleComponent(tinyxml2::XMLElement* element, int parentID);
        SOP_Read3mf::ErrorCode      handleImage3D(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleFunctionFromImage3D(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      handleLevelSet(tinyxml2::XMLElement* element, const int objID);
        SOP_Read3mf::ErrorCode      handleVolumeData(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      addVolumeData(const int objID, const int volumeDataId, const UT_BoundingBox& box);
        SOP_Read3mf::ErrorCode      addFieldVolumes(const int objID, const VolumeFieldRef& field,
            const UT_BoundingBox& box, const std::vector<std::string>& names, bool clamp01, const std::string& what,
            std::vector<GEO_PrimVolume*>& made);
        SOP_Read3mf::ErrorCode      readFieldRef(tinyxml2::XMLElement* element, const std::string& what,
            VolumeFieldRef& field);
        void                        handleBasematerialNames(tinyxml2::XMLElement* element);
        SOP_Read3mf::ErrorCode      loadImageChannels(const Image3DData& image, const std::vector<int>& channels,
            std::vector<std::vector<float>>& stacks, const std::string& what);
        SOP_Read3mf::ErrorCode      handleVertices(tinyxml2::XMLElement* element, int& numVertices, const int objID);
        SOP_Read3mf::ErrorCode      handleTriangles(tinyxml2::XMLElement* element, int& numTriangles, const int objID);
        SOP_Read3mf::ErrorCode      handleTriangle(tinyxml2::XMLElement* element, int& numTriangles, const int objID,
            GU_Detail* objGdp, UT_Map<PointKey, GA_Offset>& pointDict, GA_RWHandleID& obj_h, GA_RWHandleV3& Cd_h,
            GA_RWHandleF& alpha_h, GA_RWHandleV2& UV_h, GA_RWHandleS& material_h,
            GA_RWHandleS& override_h, TriangleState& triangleState);
        SOP_Read3mf::ErrorCode      clearData();
        PixelColor                  convertHexStringToPixelColor(const std::string& hex_string);
        SOP_Read3mf::ErrorCode      colorFromTexture(const TextureGroupData &textureData, int pindex, PixelColor& returnColor);
        SOP_Read3mf::ErrorCode      colorFromMulti(const MultiData &multiData, int pindex, PixelColor& returnColor);
        SOP_Read3mf::ErrorCode      setColorAttrs(GU_Detail* objGdp, const int groupID, const PixelColor& defaultColor,
            const std::vector<PixelColor>* colorArray, bool opaque, const bool useBase, const std::vector<PixelColor>* basematArray,
            GU_PrimPoly *poly, const int p1, const int p2, const int p3, GA_RWHandleV3& Cd_h, GA_RWHandleF& alpha_h);
        SOP_Read3mf::ErrorCode      setTextureAttrs(GU_Detail* objGdp, const int groupID,
            const std::vector<UT_Vector2>* coordArray, GU_PrimPoly *poly,
            const int p1, const int p2, const int p3, GA_RWHandleV2& UV_h);
        SOP_Read3mf::ErrorCode      bindAttrHandles(GU_Detail* objGdp);
        SOP_Read3mf::ErrorCode      makeOpaqueTexture(exint groupID, std::string texturePath, std::string& newPath);
    };
} // End HDK_Sample namespace

#endif
