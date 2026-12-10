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

#include <GU/GU_Detail.h>
#include <OP/OP_Operator.h>
#include <OP/OP_Director.h>
#include <OP/OP_Network.h>
#include <OP/OP_AutoLockInputs.h>
#include <OP/OP_OperatorTable.h>
#include <OP/OP_Parameters.h>
#include <OP/OP_Layout.h>
#include <CH/CH_Manager.h>
#include <PRM/PRM_Include.h>
#include <UT/UT_DSOVersion.h>
#include <cstddef>
#include <string>
#include <cmath> // for std::pow
#include <cstdio> // for std::sscanf
#include <cctype> // for std::tolower
#include <cstdlib> // for std::strtol
#include <functional>
#include <memory>
#include <algorithm> // for std::equal
#include <filesystem>
//#include <format> // This version of C++ is too old to use this, alas.
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <ctime>
#include <SOP/SOP_Node.h>
#include <UT/UT_Console.h>
#include <UT/UT_String.h>
#include <UT/UT_PtrArray.h>
#include <GU/GU_PrimPoly.h>
#include <GU/GU_PrimPacked.h>
#include <GU/GU_PackedGeometry.h>
#include <GU/GU_PrimVolume.h>
#include <GEO/GEO_PrimVolume.h>
#include <UT/UT_Interrupt.h>
#include <GEO/GEO_Primitive.h>
#include <GEO/GEO_PrimPoly.h> // Do I need this if I'm not just doing my simple test?
#include <GA/GA_Types.h>
#include <GA/GA_MergeOptions.h>
#include <VOP/VOP_Node.h>
//#include <UT/UT_Error.h>
#include <PY/PY_Python.h>
#include <PY/PY_AutoObject.h>
#include <PY/PY_InterpreterAutoLock.h>
#include <filesystem>
#include <sys/stat.h>
#include <minizip/zip.h>
#include <minizip/unzip.h>
#include <minizip/ioapi.h>
#include <zlib.h> 
#include "tinyxml2.h"
//#include <boost/uuid/uuid.hpp>
//#include <boost/uuid/uuid_generators.hpp>
//#include <boost/uuid/uuid_io.hpp>
#define STB_IMAGE_IMPLEMENTATION // For image loading
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION // For image writing
#include "stb_image_write.h"
#include <cstdlib> // for free()
#include <unordered_set>
#include <limits.h>

#include "SOP_Read3mf.h"

namespace fs = std::filesystem;
using namespace HDK_Sample;
using namespace tinyxml2;


namespace HDK_Sample {

// I use a "snap to grid" approach to make sure my hash operators such as
// < and == behave rationally with each other. The idea is that within some
// small tolerance, vertices that have some small fluff to their positions but
// really want to associate witht he same point should be able to do so.
struct PointKey {
    UT_Vector3 pos;

    // We use a snap function that mimics Houdini's internal rounding
    void getSnapped(long long &ix, long long &iy, long long &iz) const {
        // We use 1.0 / tolerance to get the number of "grid units" per 1 unit of space
        // Using a double here prevents precision loss during the scaling
        const double scale = 1.0 / SYS_FTOLERANCE;
        
        ix = static_cast<long long>(std::floor(pos.x() * scale + 0.5));
        iy = static_cast<long long>(std::floor(pos.y() * scale + 0.5));
        iz = static_cast<long long>(std::floor(pos.z() * scale + 0.5));
    }
   
    // Add this for UT_Map compatibility
    size_t hash() const {
        size_t seed = 0;
        long long x, y, z;
        getSnapped(x, y, z);
        SYShashCombine(seed, x);
        SYShashCombine(seed, y);
        SYShashCombine(seed, z);

        return seed;
    }

    bool operator==(const PointKey& other) const {
        long long x1, y1, z1, x2, y2, z2;
        getSnapped(x1, y1, z1);
        other.getSnapped(x2, y2, z2);

        return (x1 == x2 && y1 == y2 && z1 == z2);
    }
};


// This tells hboost (and UT_Map) how to use our hash() method
inline size_t hash_value(const PointKey& key) {
    return key.hash();
}


// The << operator for debug logging with PointKey. LOG_DEBUG needs to see this, so we keep it here.
std::ostream& operator<<(std::ostream& os, const PointKey& pk) {
    // Since UT_Vector3 has an operator<<, we can use pk.pos directly
    os << "{pos: " << pk.pos << "}";
    return os;
}
} // end HDK_Sample

// Provide entry point for installing this SOP. This has to be outside the HDK_Sample namespace so Houdini sees it
void
newSopOperator(OP_OperatorTable *table)
{
    table->addOperator(new OP_Operator(
        "hdk_read3mf",
        "Read3mf",
        SOP_Read3mf::myConstructor,
        SOP_Read3mf::myTemplateList,
        0, // min sources
        0, // max sources
        nullptr
        ));
}

// SOP parameter names.
static PRM_Name names[] = {
    PRM_Name("flip", "Flip Normals"),   // Houdini has the opposite winding order
    PRM_Name("build", "Apply Build Instructions"), // Render only the objects listed in the 3mf build instructions
    PRM_Name("geo", "Only Geometry"),   // Only import geometry -- no color or texture
    PRM_Name("overrideShader", "Shader Override"), // Uses a single shader for multiple textures
    PRM_Name("debug", "Debug"),         // Some extra info printed to std::clog
    PRM_Name("timer", "Timer"),         // Record how long it takes to read in the model
    PRM_Name("filename", "File Name"),  // 3mf file name
    PRM_Name("assets", "Asset Folder"),// Folder in which to unpack the 3mf file
    PRM_Name("readBtn", "Read"),        // Read it
    // Listed last so the indices above don't shift. The order in the parameter pane is set by myTemplateList.
    PRM_Name("convertSRGB", "Convert sRGB"), // 3mf colors are sRGB, Houdini's Cd is linear
    PRM_Name("packInstances", "Read Instances as Packed Primitives"), // Build items and components as packed primitives
    PRM_Name("maxVoxels", "Maximum Voxels (Millions)"), // Largest volume (level set, color, property, material) to make
    PRM_Name("viewportPreview", "Viewport Preview"), // Show multiproperties stacks as they render, in the viewport
};

// The folders the parameters are in, and how many parameters each holds (myTemplateList)
static PRM_Name     foldersName("folders", "Folders");
static PRM_Default  folders[] = {
    PRM_Default(3, "Objects"),
    PRM_Default(4, "Color & Materials"),
    PRM_Default(1, "Volumes"),
    PRM_Default(2, "Debug and Timing"),
};

// SOP parameter defaults
static PRM_Default  flipit(1);  // Houdini winds in opposite order of 3mf
static PRM_Default  buildit(1); // By default, we should apply these
static PRM_Default  geo(0);     // By default, we'll read in everything
static PRM_Default  overrideIt(0); // Use a single shader for many textures
static PRM_Default  convertit(1); // 3mf colors are sRGB and Houdini's Cd is linear, so convert by default
static PRM_Default  debugit(0); // Turn on during development or major debugging
static PRM_Default  timeit(0);  // Record how long it takes to read in the model
static PRM_Default  previewit(1); // Make the viewport show multiproperties stacks as they render
static PRM_Default  packit(0);  // By default, unpack instances into full copies, as earlier versions did
static PRM_Default  maxvoxelsn(134);  // about 512 x 512 x 512
static PRM_Range    maxVoxelsRange(PRM_RANGE_RESTRICTED, 1, PRM_RANGE_UI, 1000);
static PRM_Default  filen(0, "my-model.3mf");
static PRM_Default  assetsn(0, SOP_Read3mf::EXTRACTFOLDER_DEFAULT.data());


// SOP parameter template
// type, vector size, nameptr, defaultsptr, choiceptr, rangeptr, callbackfunc, ...
// To set help text, though, you need the spareptr to be set to 0 and the the paramgroup set to 1.
PRM_Template
SOP_Read3mf::myTemplateList[] = {
    PRM_Template(PRM_FILE_E,	1, &names[6], &filen, 0, 0, 0, 0, 1, "Name of the 3mf input file."),
    PRM_Template(PRM_DIRECTORY_E,    1, &names[7], &assetsn, 0, 0, 0, 0, 1, "Folder in which to unpack the 3mf archive."),
    PRM_Template(PRM_CALLBACK,  1, &names[8], 0, 0, 0, &SOP_Read3mf::read, 0, 1, "Read in the 3mf model."),
    PRM_Template(PRM_SWITCHER,  sizeof(folders) / sizeof(PRM_Default), &foldersName, folders),
    // Objects
    PRM_Template(PRM_TOGGLE,    1, &names[1], &buildit, 0, 0, 0, 0, 1, "Apply 3mf build instructions and render only what is listed in them."),
    PRM_Template(PRM_TOGGLE,    1, &names[10], &packit, 0, 0, 0, 0, 1, "Bring in each placed object as a packed primitive, and objects made of components as packed primitives holding packed primitives, so each mesh is stored once. Takes effect the next time Read is pressed."),
    PRM_Template(PRM_TOGGLE,	1, &names[0], &flipit, 0, 0, 0, 0, 1, "Flip Houdini normals to match 3mf normals."),
    // Color & Materials
    PRM_Template(PRM_TOGGLE,    1, &names[2], &geo, 0, 0, 0, 0, 1, "Only read in geometry -- no color or texture."),
    PRM_Template(PRM_TOGGLE,    1, &names[9], &convertit, 0, 0, 0, 0, 1, "Convert the sRGB colors in the 3mf file to Houdini's linear Cd. Takes effect the next time Read is pressed."),
    PRM_Template(PRM_TOGGLE,    1, &names[3], &overrideIt, 0, 0, 0, 0, 1, "Use one shader for many textures."),
    PRM_Template(PRM_TOGGLE,    1, &names[12], &previewit, 0, 0, 0, 0, 1, "Make the viewport show multiproperties (stacks of layers: a base material, colors and textures) as they render. Houdini's viewport shows only the bottom layer of a stack's shader network, so Read3mf sets the stack's top shader node to show the blend instead: the color attribute Cd for a stack of colors, and for a stack with a texture an image of the whole stack, baked into the Asset Folder (<image>_preview<id>.png). Off: no images are baked, which saves time and space for large textures, and the viewport shows each stack's bottom layer. Renders and Save3mf aren't affected either way. Takes effect the next time Read is pressed."),
    // Volumes
    PRM_Template(PRM_INT,       1, &names[11], &maxvoxelsn, 0, &maxVoxelsRange, 0, 0, 1, "The most voxels, in millions, that Read3mf makes for one volume: a level set, each of a color's three volumes, or the volume of a property or material. Each million voxels takes about 4 MB per volume, so a color (three volumes) at 134 million takes about 1.6 GB. A level set that needs more stops the read with an error; raise this if your computer has the memory. A color, property or material that needs more is read with larger voxels so it fits, with a warning. 134 (the default) is about 512 x 512 x 512. Takes effect the next time Read is pressed."),
    // Debug and Timing
    PRM_Template(PRM_TOGGLE,    1, &names[5], &timeit, 0, 0, 0, 0, 1, "Report the time it took to read in the model."),
    PRM_Template(PRM_Type(PRM_TOGGLE) | PRM_TYPE_INVISIBLE,    1, &names[4], &debugit, 0, 0, 0, 0, 1, "Print debug information."),
    PRM_Template(),
};


/*
 * --------------------------------------------------------------------------------
 * UTILITY FUNCTIONS
 * --------------------------------------------------------------------------------
 */

namespace HDK_Sample {
//
// Utility function to ensure all parent directories exist for a given file path.
// Return true if the directories were created or already exist.
//
bool
createAllDirectories(const std::string& dir_path) {
    // Convert the dir path string to a std::filesystem::path object.
    fs::path p(dir_path);

    // Create the directories recursively.
    try {
        if (!fs::create_directories(dir_path)) {
            // Check if the directory creation failed, and it truly doesn't exist.
            if (!fs::exists(dir_path)) {
                return false;
            }
            // Otherwise, creation might have returned false because it already existed,
            // which is fine.
        }
        return true;

    } catch (const fs::filesystem_error& e) {
        // Handle potential errors like permission denied, invalid path, etc.
        std::cerr << "Error: Filesystem Error creating directories: " << e.what() << std::endl;
        return false;
    }
}


//
// Utility function to ensure all parent directories exist for a given file path.
// Return true if the directories were created or already exist.
//
bool
createIntermediateDirectories(const std::string& full_file_path) {
    // Convert the file path string to a std::filesystem::path object.
    fs::path p(full_file_path);
    
    // Extract the directory portion of the path.
    fs::path dir_path = p.parent_path();

    // Create the directories recursively.
    try {
        if (!fs::create_directories(dir_path)) {
            // Check if the directory creation failed, and it truly doesn't exist.
            if (!fs::exists(dir_path)) {
                return false;
            }
            // Otherwise, creation might have returned false because it already existed,
            // which is fine.
        }
        return true;

    } catch (const fs::filesystem_error& e) {
        // Handle potential errors like permission denied, invalid path, etc.
        std::cerr << "Error: Filesystem Error creating directories: " << e.what() << std::endl;
        return false;
    }
}


//
// Unzip archive into a folder.
//
SOP_Read3mf::ErrorCode
unzipArchive(const std::string& filename, const std::string& extractFolder) {
    if (!createAllDirectories(extractFolder)) {
        std::cerr << "Error: Could not create folder into which to unpack the 3mf archive." << std::endl;
        return SOP_Read3mf::ErrorCode::FILE_FAILURE;
    }
    if (!fs::exists(fs::path(filename))) {
        std::cerr << "Error: The 3mf archive file " << filename << " does not exist." << std::endl;
        return SOP_Read3mf::ErrorCode::FILE_FAILURE;
    }

    // Unzip and unpack the 3mf archive
    unzFile zip_file = unzOpen(filename.c_str());
    if (!zip_file) {
        std::cerr << "Error: Cannot open 3mf file " << filename << std::endl;
        return SOP_Read3mf::ErrorCode::ZIP_FAILURE;
    }
    int err = unzGoToFirstFile(zip_file);
    if (err != UNZ_OK) {
        std::cerr << "Error: Failed to go to first file in 3mf archive." << std::endl;
        unzClose(zip_file);
        return SOP_Read3mf::ErrorCode::ZIP_FAILURE;
    }
    do {
        char filename_inzip[256];
        unz_file_info file_info;
        err = unzGetCurrentFileInfo(zip_file, &file_info, filename_inzip, sizeof(filename_inzip), NULL, 0, NULL, 0);
        if (err != UNZ_OK) {
            std::cerr << "Error: Failed to get info for a file in the 3mf archive." << std::endl;
            unzClose(zip_file);
            return SOP_Read3mf::ErrorCode::ZIP_FAILURE;
        }

        std::string filename_str = filename_inzip;
        std::string full_path = extractFolder + "/" + filename_str;
        if (filename_str.back() == '/') { // Directories end with a '/'
            if (!createAllDirectories(full_path)) {
                std::cerr << "Error: Could not create a required path in the unpacked 3mf archive." << std::endl;
                unzClose(zip_file);
                return SOP_Read3mf::ErrorCode::FILE_FAILURE;
            }
        } else {
            if (!createIntermediateDirectories(full_path)) {
                std::cerr << "Error: Could not create intermediate directories for a file when unpacking the 3mf archive." << std::endl;
                unzClose(zip_file);
                return SOP_Read3mf::ErrorCode::FILE_FAILURE;
            }
            err = unzOpenCurrentFile(zip_file); 
            if (err != UNZ_OK) {
                std::cerr << "Error: Could not open file inside 3mf archive." << std::endl;
                unzClose(zip_file);
                return SOP_Read3mf::ErrorCode::ZIP_FAILURE;;
            }
            std::ofstream outfile(full_path, std::ios::binary);
            if (!outfile.is_open()) {
                std::cerr << "Error: Could not create output file for unpacked 3mf archive." << std:: endl;
                unzCloseCurrentFile(zip_file);
                unzClose(zip_file);
                return SOP_Read3mf::ErrorCode::FILE_FAILURE;
            }
            #define READ_BUFFER_SIZE 8192 // Is this what I should do??
            char buffer[READ_BUFFER_SIZE];
            int read_count;
            do {
                read_count = unzReadCurrentFile(zip_file, buffer, READ_BUFFER_SIZE);
                if(read_count < 0) {
                    std::cerr << "Error: Read error on file: " << filename_str << std::endl;
                    outfile.close();
                    unzCloseCurrentFile(zip_file);
                    unzClose(zip_file);
                    return SOP_Read3mf::ErrorCode::ZIP_FAILURE;
                }
                if (read_count > 0) {
                    outfile.write(buffer, read_count);
                }
            } while (read_count > 0);
            outfile.close();
            unzCloseCurrentFile(zip_file);
        }
        err = unzGoToNextFile(zip_file);
    } while (err == UNZ_OK);
    if (err != UNZ_END_OF_LIST_OF_FILE && err != UNZ_OK) {
        std::cerr << "Error: unpacking of 3mf archive failed." << std::endl;
        unzClose(zip_file);
        return SOP_Read3mf::ErrorCode::ZIP_FAILURE;
    }
    unzClose(zip_file);
    return SOP_Read3mf::ErrorCode::SUCCESS;
}


//
// Determine which types of decor decorate this model, if any.
//
class DecorFeatureVisitor : public tinyxml2::XMLVisitor {
public:
    // Boolean flags for each specific 3MF feature
    bool hasColorGroups = false;
    bool hasTextureGroups = false;
    bool hasBaseMaterials = false;
    bool hasMultiProperties = false;
    bool hasCompositeMaterials = false;

    virtual bool VisitEnter(const tinyxml2::XMLElement& element, const tinyxml2::XMLAttribute*) override {
        const char* name = element.Value();
        if (!name) return true;

        // Check each tag and set the corresponding flag
        if      (!strcmp(name, "m:colorgroup"))         hasColorGroups = true;
        else if (!strcmp(name, "m:texture2dgroup"))     hasTextureGroups = true;
        else if (!strcmp(name, "basematerials"))        hasBaseMaterials = true;
        else if (!strcmp(name, "m:multiproperties"))    hasMultiProperties = true;
        else if (!strcmp(name, "m:compositematerials")) hasCompositeMaterials = true;

        // Optimization: If all flags are true, we can stop scanning the XML
        if (hasColorGroups && hasTextureGroups && hasBaseMaterials && 
            hasMultiProperties && hasCompositeMaterials) {
            return false; 
        }

        return true; // Keep walking the tree
    }
};


//
// Get a timestamp accurate enough for millisecond measurements.
//
//std::chrono::time_point<std::chrono::system_clock>
auto
generateTimestamp() {
    auto now = std::chrono::high_resolution_clock::now();
    return now;
}


//
// Parse a 12-component 3MF transform string directly into a UT_Matrix4.
// From the 3mf specs:
// When objects need to be transformed for rotation, scaling, or translation purposes, row-
// major affine 3D matrices (4x4) are used. The matrix SHOULD NOT be singular or nearly
// singular. Transforms are of the form, where only the first 3 column values are specified. The last
// column is never provided, and has the fixed values 0.0, 0.0, 0.0, 1.0. (It's "implicit".) When specified as an
// attribute value, matrices have the form "m00 m01 m02 m10 m11 m12 m20 m21 m22 m30
// m31 m32" where each value is a decimal number of arbitrary precision.
//
// Note that Houdini's matrices are stored in row-major format.
//
// Returns true upon success.
//
bool
parseTransformString(const std::string& transformString, UT_Matrix4& matrix) {

    matrix.identity(); // Start with identity matrix (sets the implicit 4th row [0, 0, 0, 1])
    
    std::stringstream st(transformString);
    fpreal value;
    int index = 0;

    while (st >> value && index < 12) {
        // Map the flat index (0-11) to the matrix (row, col) indices:
        int row = index / 3;
        int col = index % 3;
        matrix(row, col) = value;

        index++;
    }

    if (index != 12) {
        std::cerr << "Warning: Read " << index << " transform elements, expected 12." << std::endl;
        return false;
    }
    
    return true;
}


//
// 3mf colors are sRGB, but Houdini's Cd is linear. Decode one channel from sRGB to linear
// (IEC 61966-2-1 transfer function).
//
static inline float
srgbToLinear(float c) {
    const double v = static_cast<double>(c);
    return static_cast<float>(v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4));
}


//
// Encode one channel from linear to sRGB (the inverse of srgbToLinear()), clamped to 0..1. Used for the viewport
// preview images (SOP_Read3mf::makeMultiPreview()).
//
static inline float
linearToSRGB(float c) {
    if (!(c > 0.0f)) {  // Negative or NaN
        return 0.0f;
    }
    if (c >= 1.0f) {
        return 1.0f;
    }
    const double v = static_cast<double>(c);
    return static_cast<float>(v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055);
}


//
// Decode the RGB of a color from sRGB to linear. Alpha is not color data, so it is left alone.
//
static inline void
decodeSRGB(PixelColor &color) {
    color.rgb[0] = srgbToLinear(color.rgb[0]);
    color.rgb[1] = srgbToLinear(color.rgb[1]);
    color.rgb[2] = srgbToLinear(color.rgb[2]);
}


//
// True if any color in the colorgroups has an RGB channel that decoding from sRGB changed. The decode leaves
// a channel at exactly 0 or exactly 1 as it was and moves every other value, so this is the same as asking
// whether any channel is strictly between 0 and 1 -- which can be checked on the decoded colors as well as
// on the originals. Only colorgroups are looked at: texture pixels are sRGB image data in any file, so
// decoding them is right even when the file came from an old Save3mf.
//
static bool
anyColorChangedBySRGB(const std::unordered_map<int, std::vector<PixelColor>> &colorgroups) {
    for (const auto &group : colorgroups) {
        for (const PixelColor &color : group.second) {
            for (int i = 0; i < 3; ++i) {
                if (color.rgb[i] > 0.0f && color.rgb[i] < 1.0f) {
                    return true;
                }
            }
        }
    }
    return false;
}


//
// Save3mf writes its Application metadata as "Houdini 3MF Export <major>.<minor>". Versions before 3.1 wrote
// the Cd values into the file as they were, without encoding them as sRGB.
//
static constexpr const char*    SAVE3MF_APPLICATION_PREFIX = "Houdini 3MF Export ";
static constexpr int            SAVE3MF_SRGB_MAJOR = 3;
static constexpr int            SAVE3MF_SRGB_MINOR = 1;


//
// True if the Application metadata says the file was written by a Save3mf older than the first version that
// encoded its colors as sRGB. A file from any other application, or one whose version we can't read, is not
// flagged -- 3mf colors are supposed to be sRGB, so for those it is right to decode them.
//
static bool
isFromPreSRGBSave3mf(const std::string &application) {
    const std::string prefix(SAVE3MF_APPLICATION_PREFIX);
    if (application.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    int major = 0;
    int minor = 0; // Stays 0 if the version is just "3"
    if (std::sscanf(application.c_str() + prefix.size(), "%d.%d", &major, &minor) < 1) {
        return false;
    }
    return major < SAVE3MF_SRGB_MAJOR || (major == SAVE3MF_SRGB_MAJOR && minor < SAVE3MF_SRGB_MINOR);
}


//
// The text of the warning for colors decoded from a file written by an old Save3mf.
//
static std::string
oldSaveWarningText(const std::string &application) {
    return "This file was written by '" + application + "', before Save3mf converted colors to sRGB, "
        "and it has colors that would be affected. "
        "With Convert sRGB on, its colors will import darker than the originals. "
        "Turn Convert sRGB off and press Read again to reproduce them.";
}


//
// The 3mf extensions Read3mf currently understands, by namespace. A file lists the extensions it can't be read
// correctly without in the "requiredextensions" attribute of its <model> element, as namespace prefixes.
//   Materials: colors, textures, base materials and multiproperties (composite materials aren't supported, and
//              say so on their own).
//   Production: its UUIDs are harmless to ignore, and a p:path to another model file stops the import with
//              its own error.
//   Volumetric: level sets and volume data (color, composite, properties) whose functions are functionfromimage3d.
//              Other kinds of function (the Implicit Extension's) are warned about on their own.
//
static const char* const SUPPORTED_EXTENSION_NAMESPACES[] = {
    "http://schemas.microsoft.com/3dmanufacturing/material/2015/02",
    "http://schemas.microsoft.com/3dmanufacturing/production/2015/06",
    "http://schemas.3mf.io/3dmanufacturing/volumetric/2022/01",
};


//
// An element's or attribute's name without its namespace prefix: "v:levelset" gives "levelset". Extension elements
// are matched by this, since the prefix is the file's choice.
//
static const char*
localName(const char* name) {
    if (!name) {
        return "";
    }
    const char* colon = strrchr(name, ':');
    return colon ? colon + 1 : name;
}


//
// True for the 3mf Volumetric and Implicit Extensions' resource elements (by local name), which the geometry pass
// handles or warns about, so the material pass passes over them quietly.
//
static bool
isVolumetricResource(const char* name) {
    const char* local = localName(name);
    return strcmp(local, "image3d") == 0 || strcmp(local, "functionfromimage3d") == 0
        || strcmp(local, "volumedata") == 0 || strcmp(local, "implicitfunction") == 0
        || strcmp(local, "function") == 0;
}


//
// A readable name for a 3mf extension namespace, for the unsupported-extension warning. Matched loosely on a
// word in the namespace, so newer versions of an extension still get a name. Empty if we don't recognize it.
//
static std::string
extensionDisplayName(const std::string &ns) {
    static const std::pair<const char*, const char*> names[] = {
        {"/slice/", "Slice"},
        {"/beamlattice/", "Beam Lattice"},
        {"/securecontent/", "Secure Content"},
        {"/volumetric/", "Volumetric"},
        {"/implicit/", "Implicit"},
        {"/displacement/", "Displacement"},
        {"/booleanoperations/", "Boolean Operations"},
        {"/material/", "Materials"},
        {"/production/", "Production"},
    };
    for (const auto &[word, name] : names) {
        if (ns.find(word) != std::string::npos) {
            return name;
        }
    }
    return "";
}


//
// Look at the <model> element's requiredextensions and return a description of each one Read3mf doesn't
// support, e.g. "Slice (http://schemas.microsoft.com/3dmanufacturing/slice/2015/07)", joined with "; ".
// Empty if they're all supported, or there are none. Each prefix is looked up through the element's own
// xmlns:<prefix> declarations, since the spec says it must be declared there.
//
static std::string
unsupportedRequiredExtensions(const tinyxml2::XMLElement *model) {
    const char *required = model->Attribute("requiredextensions");
    if (!required) {
        return "";
    }
    std::string result;
    std::istringstream prefixes(required);
    std::string prefix;
    while (prefixes >> prefix) {
        const char *ns_c = model->Attribute(("xmlns:" + prefix).c_str());
        std::string description;
        if (!ns_c) {
            description = "'" + prefix + "' (a prefix with no namespace declared for it)";
        } else {
            std::string ns(ns_c);
            bool supported = false;
            for (const char *known : SUPPORTED_EXTENSION_NAMESPACES) {
                if (ns == known) {
                    supported = true;
                    break;
                }
            }
            if (supported) {
                continue;
            }
            std::string name = extensionDisplayName(ns);
            description = name.empty() ? ns : name + " (" + ns + ")";
        }
        if (!result.empty()) {
            result += "; ";
        }
        result += description;
    }
    return result;
}


//
// The text of the warning for a file that requires extensions we don't support.
//
static std::string
unsupportedExtensionsWarningText(const std::string &extensions) {
    return "This file requires 3mf extensions that Read3mf does not currently support: " + extensions
        + ". Anything in the file that depends on them is ignored, so the import may be incomplete or wrong.";
}


//
// The Production Extension lets a component or a build item name the model file its object lives in, with a
// "path" attribute in the extension's namespace. That's "p:path" in nearly every file, but the prefix is the
// file's choice, so accept any prefix. Returns the attribute's value, or nullptr if the element has none.
//
static const char*
productionPathAttribute(const tinyxml2::XMLElement *element) {
    for (const tinyxml2::XMLAttribute *attr = element->FirstAttribute(); attr; attr = attr->Next()) {
        const char *colon = strrchr(attr->Name(), ':');
        if (colon && strcmp(colon + 1, "path") == 0) {
            return attr->Value();
        }
    }
    return nullptr;
}


//
// True if two part names in a 3mf package name the same part. Part names are not case sensitive, and may or
// may not start with a slash.
//
static bool
samePartName(const std::string &a, const std::string &b) {
    auto withoutSlash = [](const std::string &s) { return (!s.empty() && s[0] == '/') ? s.substr(1) : s; };
    const std::string x = withoutSlash(a);
    const std::string y = withoutSlash(b);
    return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(),
        [](unsigned char c1, unsigned char c2) { return std::tolower(c1) == std::tolower(c2); });
}


//
// True if a component or build item says its object is in a model file other than the root model file,
// which is the only one we read. The file it names is returned in otherFile. A path that names the root
// model file itself, or an empty one, is not a reference to somewhere else.
//
static bool
refersToOtherModelFile(const tinyxml2::XMLElement *element, const std::string &rootModelPart, std::string &otherFile) {
    const char *path = productionPathAttribute(element);
    if (!path || !*path || samePartName(path, rootModelPart)) {
        return false;
    }
    otherFile = path;
    return true;
}


//
// The name of an element's Production Extension path attribute ("p:path" in nearly every file, but the prefix
// is the file's choice), or an empty string if it has none.
//
static std::string
productionPathAttributeName(const tinyxml2::XMLElement *element) {
    for (const tinyxml2::XMLAttribute *attr = element->FirstAttribute(); attr; attr = attr->Next()) {
        const char *colon = strrchr(attr->Name(), ':');
        if (colon && strcmp(colon + 1, "path") == 0) {
            return attr->Name();
        }
    }
    return "";
}


//
// A part name in a 3mf package as written, minus any leading slash: "/3D/Objects/object_1.model" gives
// "3D/Objects/object_1.model", which is its path relative to the folder the package was unpacked into.
//
static std::string
partRelativePath(const std::string &part) {
    return (!part.empty() && part[0] == '/') ? part.substr(1) : part;
}


//
// What's wrong with a part name used in a path attribute, or an empty string if nothing is. The 3mf Core
// Specification: "Part names MUST use absolute paths, meaning all paths begin with "/". Part names MUST NOT be
// empty or lead with a period (e.g. "/3D/.png" or "/3D/")." A ".." step is also refused, since it would lead
// outside the package.
//
static std::string
partNameProblem(const std::string &part) {
    if (part.empty() || part[0] != '/') {
        return "is a relative path. Paths to parts of a 3mf package must be absolute, starting with '/'";
    }
    if (part.back() == '/') {
        return "names a folder, not a file";
    }
    const std::string fileName = part.substr(part.rfind('/') + 1);
    if (fileName[0] == '.') {
        return "has a file name starting with a period (not allowed in a 3mf part name)";
    }
    std::istringstream steps(part.substr(1));
    std::string step;
    while (std::getline(steps, step, '/')) {
        if (step == "..") {
            return "leads outside the 3mf package";
        }
    }
    return "";
}


//
// A part name as a lookup key. Part names are not case sensitive, so lower case, and without a leading slash.
//
static std::string
partKey(const std::string &part) {
    std::string key = partRelativePath(part);
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
    return key;
}


//
// The model files, other than the root model file, that the root model file's components and build items refer
// to through the Production Extension's path attribute, in the order they're first used, each listed once. Every
// reference also goes into spellings, as written, since the same file can be named in more than one way.
//
static void
collectReferencedParts(tinyxml2::XMLElement *root, const std::string &rootModelPart, std::vector<std::string> &parts,
                       std::vector<std::string> &spellings) {
    std::unordered_set<std::string> seen;
    auto note = [&](const tinyxml2::XMLElement *element) {
        std::string otherFile;
        if (!refersToOtherModelFile(element, rootModelPart, otherFile)) {
            return;
        }
        spellings.push_back(otherFile); // every reference, as written, so each one's name can be checked
        if (seen.insert(partKey(otherFile)).second) {
            parts.push_back(otherFile);
        }
    };
    if (tinyxml2::XMLElement *resources = root->FirstChildElement("resources")) {
        for (tinyxml2::XMLElement *object = resources->FirstChildElement("object"); object;
             object = object->NextSiblingElement("object")) {
            for (tinyxml2::XMLElement *components = object->FirstChildElement("components"); components;
                 components = components->NextSiblingElement("components")) {
                for (tinyxml2::XMLElement *component = components->FirstChildElement("component"); component;
                     component = component->NextSiblingElement("component")) {
                    note(component);
                }
            }
        }
    }
    if (tinyxml2::XMLElement *build = root->FirstChildElement("build")) {
        for (tinyxml2::XMLElement *item = build->FirstChildElement("item"); item; item = item->NextSiblingElement("item")) {
            note(item);
        }
    }
}


//
// The largest id of any resource (object, color group, texture, and so on) in a model file, or 0 if it has none.
//
static int
largestResourceId(tinyxml2::XMLElement *root) {
    int largest = 0;
    if (tinyxml2::XMLElement *resources = root->FirstChildElement("resources")) {
        for (tinyxml2::XMLElement *resource = resources->FirstChildElement(); resource;
             resource = resource->NextSiblingElement()) {
            int id = 0;
            if (resource->QueryIntAttribute("id", &id) == tinyxml2::XML_SUCCESS && id > largest) {
                largest = id;
            }
        }
    }
    return largest;
}


//
// Every model file in a 3mf package numbers its resources on its own, so object 1 in a referenced model file and
// object 1 in the root model file are different objects. The rest of Read3mf keeps one table of each kind of
// resource, keyed by id, so before a referenced model file is read, give each of its resources a new id, starting
// at nextId, that no other file uses, and change every reference to them inside that file to match: the "pid",
// "texid", "objectid" and "matid" attributes, the Volumetric Extension's "functionid", "meshid", "image3did",
// "volumeid" and "basematerialid", and each entry of a "pids" list. idMap gets old id -> new id. Each
// object also gets a "read3mf_fileid" attribute holding the id it had in the file, so Read3mf can still report it.
//
// The Production Extension allows a component in a referenced model file to refer only to objects in that same
// file, and a consumer MUST report an error for one that names another file. Returns false, with error set, for
// that, and for a file that uses the same id twice. Unknown references are left alone for the usual checks.
//
static bool
renumberResourceIds(tinyxml2::XMLElement *root, const std::string &part, int &nextId,
                    std::unordered_map<int, int> &idMap, std::string &error) {
    tinyxml2::XMLElement *resources = root->FirstChildElement("resources");
    if (!resources) {
        return true;
    }

    // New ids for the resources the file defines
    for (tinyxml2::XMLElement *resource = resources->FirstChildElement(); resource;
         resource = resource->NextSiblingElement()) {
        int id = 0;
        if (resource->QueryIntAttribute("id", &id) != tinyxml2::XML_SUCCESS) {
            continue;
        }
        if (!idMap.emplace(id, nextId).second) {
            error = "The model file '" + part + "' uses the resource id " + std::to_string(id) + " more than once.";
            return false;
        }
        if (strcmp(resource->Name(), "object") == 0) {
            resource->SetAttribute("read3mf_fileid", id);
        }
        resource->SetAttribute("id", nextId);
        ++nextId;
    }

    auto newId = [&](const char *value, std::string &result) -> bool {
        char *end = nullptr;
        long id = std::strtol(value, &end, 10);
        if (end == value || *end != '\0') {
            return false;
        }
        auto it = idMap.find(static_cast<int>(id));
        if (it == idMap.end()) {
            return false;
        }
        result = std::to_string(it->second);
        return true;
    };

    // Point every reference at the new ids. Walked without recursion, since a mesh can have millions of children.
    std::vector<tinyxml2::XMLElement *> stack;
    for (tinyxml2::XMLElement *resource = resources->FirstChildElement(); resource;
         resource = resource->NextSiblingElement()) {
        stack.push_back(resource);
    }
    std::vector<std::pair<std::string, std::string>> changes;
    while (!stack.empty()) {
        tinyxml2::XMLElement *element = stack.back();
        stack.pop_back();

        // Vertices hold only coordinates, so there's nothing to change in them
        if (strcmp(element->Name(), "vertices") == 0) {
            continue;
        }

        if (strcmp(element->Name(), "component") == 0) {
            std::string pathName = productionPathAttributeName(element);
            if (!pathName.empty()) {
                const char *path = element->Attribute(pathName.c_str());
                if (path && *path && partKey(path) != partKey(part)) {
                    error = "The model file '" + part + "' has a component that refers to the model file '"
                        + std::string(path) + "'. Only the root model file of a 3mf package may refer to other model "
                        "files (3mf Production Extension), so this package is invalid.";
                    return false;
                }
                element->DeleteAttribute(pathName.c_str()); // It names this file, so it adds nothing
            }
        }

        changes.clear();
        for (const tinyxml2::XMLAttribute *attr = element->FirstAttribute(); attr; attr = attr->Next()) {
            const char *colon = strrchr(attr->Name(), ':');
            const char *local = colon ? colon + 1 : attr->Name();
            std::string replacement;
            if (strcmp(local, "pid") == 0 || strcmp(local, "texid") == 0 || strcmp(local, "objectid") == 0
                || strcmp(local, "matid") == 0 || strcmp(local, "functionid") == 0 || strcmp(local, "meshid") == 0
                || strcmp(local, "image3did") == 0 || strcmp(local, "volumeid") == 0
                || strcmp(local, "basematerialid") == 0) {
                if (newId(attr->Value(), replacement)) {
                    changes.emplace_back(attr->Name(), replacement);
                }
            } else if (strcmp(local, "pids") == 0) {
                std::istringstream ids(attr->Value());
                std::string id;
                bool changed = false;
                while (ids >> id) {
                    std::string mapped;
                    if (newId(id.c_str(), mapped)) {
                        id = mapped;
                        changed = true;
                    }
                    replacement += (replacement.empty() ? "" : " ") + id;
                }
                if (changed) {
                    changes.emplace_back(attr->Name(), replacement);
                }
            }
        }
        for (const auto &[name, value] : changes) {
            element->SetAttribute(name.c_str(), value.c_str());
        }

        for (tinyxml2::XMLElement *child = element->FirstChildElement(); child; child = child->NextSiblingElement()) {
            stack.push_back(child);
        }
    }
    return true;
}


//
// The error text for a multiproperties layer whose resource is not a color group, base materials group, or
// texture group, which are the only kinds we handle. In a valid file the usual culprit is a composite materials
// group, so say so when that's what the layer uses (compositeIds holds the ids of the composite groups we saw).
//
static std::string
unsupportedLayerMessage(const std::unordered_set<int> &compositeIds, int multiId, int layerId) {
    const std::string group = "Multiproperties group " + std::to_string(multiId);
    if (compositeIds.count(layerId)) {
        return group + " has a layer that uses composite materials group " + std::to_string(layerId)
            + ". Composite materials are not currently supported, so this model cannot be imported.";
    }
    return group + " has a layer (resource " + std::to_string(layerId) + ") that is not a color group, a base "
        "materials group, or a texture group. Those are the only kinds of layer we currently handle, so this "
        "model cannot be imported.";
}


//
// Convert 3mf color format to Houdini's. Returns default color on failure. If alpha is not specified in the string
// (only 6 hex digits instead of 8) we assume it is 1.0f.
//
PixelColor
SOP_Read3mf::convertHexStringToPixelColor(const std::string& hex_string) {
    std::string hex = hex_string;

    LOG_DEBUG(this->debug, "Entered convertHexStringToPixelColor with hex_string: " << hex_string);
    // Strip prefixes
    if (!hex.empty() && hex[0] == '#') {
        hex.erase(0, 1);
    }
    if (hex.length() >= 2 && hex.substr(0, 2) == "0x") {
        hex.erase(0, 2);
    }

    PixelColor result = DEFAULT_COLOR;
    unsigned long rgba_int = 0;

    try {
        rgba_int = std::stoul(hex, nullptr, 16);
    } catch (...) {
        LOG_DEBUG(this->debug, "Couldn't convert from hex to float version of a color");
        return result;
    }

    if (hex.length() == 8) {
        // Assuming RRGGBBAA based on your logic
        result.rgb[0] = ((rgba_int >> 24) & 0xFF) / 255.0f; // R
        result.rgb[1] = ((rgba_int >> 16) & 0xFF) / 255.0f; // G
        result.rgb[2] = ((rgba_int >> 8)  & 0xFF) / 255.0f; // B
        result.a      = ( rgba_int        & 0xFF) / 255.0f; // A
    } else if (hex.length() == 6) {
        // Standard RRGGBB
        result.rgb[0] = ((rgba_int >> 16) & 0xFF) / 255.0f;
        result.rgb[1] = ((rgba_int >> 8)  & 0xFF) / 255.0f;
        result.rgb[2] = ( rgba_int        & 0xFF) / 255.0f;
        result.a      = 1.0f;
    }
    // 3mf colors are sRGB and Houdini's Cd is linear. Alpha is left as it is.
    if (this->convertSRGB) {
        decodeSRGB(result);
    }
    LOG_DEBUG(this->debug, "Exiting convertHexStringToPixelColor");
    return result;
}


//
// C++ equivalent of vex colormap() -- sample the color of a texture at a uv
// coordinate.
//
SOP_Read3mf::ErrorCode
colormap(std::string texturePath, const UT_Vector2& uv, PixelColor& color, bool debug) {
    LOG_DEBUG(debug, "Entering colormap.");

    int width, height, numChannels;

    unsigned char *data = stbi_load(texturePath.c_str(), &width, &height, &numChannels, 4);
    if (!data) {
        std::cerr << "Error: Texture image file not found or failed to load: " << texturePath << std::endl;
        return SOP_Read3mf::ErrorCode::FILE_FAILURE;
    }
    // clamp values -- should I bother?
    // 3mf (like Houdini and VEX) puts v = 0 at the bottom of the image, but stb_image stores
    // row 0 at the top, so flip v to get the row.
    int x = static_cast<int>(uv[0] * width);
    int y = static_cast<int>((1.0f - uv[1]) * height);
    x = std::max(0, std::min(x, width - 1));
    y = std::max(0, std::min(y, height - 1));

    size_t index = (size_t)y * width * 4 + (size_t)x * 4;

    color.rgb[0] = data[index + 0] / 255.0f;
    color.rgb[1] = data[index + 1] / 255.0f;
    color.rgb[2] = data[index + 2] / 255.0f;
    color.a = data[index + 3] / 255.0f;

    stbi_image_free(data);
    LOG_DEBUG(debug, "Got r, g, b, a of " << color);

    LOG_DEBUG(debug, "Exiting colormap.");
    return SOP_Read3mf::ErrorCode::SUCCESS;
}


//
// Convert color to 3mf format hex string.
//
std::string
convertColorToHexString(PixelColor color, bool debug) {
    // Should I bother to check if the number is actually between 0 and 1?
    int rScaled = static_cast<int>(std::round(color.rgb[0] * 255.0f));
    int gScaled = static_cast<int>(std::round(color.rgb[1] * 255.0f));
    int bScaled = static_cast<int>(std::round(color.rgb[2] * 255.0f));
    int aScaled = static_cast<int>(std::round(color.a * 255.0f));

    // convert to hex
    std::stringstream st;

    // Set the stream flags once:
    //   std::hex: output in hexadecimal format
    //   std::uppercase: use uppercase letters (optional, lower 'x' is default)
    //   std::setfill('0'): use '0' for padding
    st << "#" 
    << std::hex 
    << std::setfill('0');

    // Insert each scaled value with a width of 2
    st << std::setw(2) << rScaled
    << std::setw(2) << gScaled
    << std::setw(2) << bScaled
    << std::setw(2) << aScaled;

    LOG_DEBUG(debug, "In convertColorToHexString we now have color " << st.str());

    // Get the final string
    return st.str();
}


/*
//
// Blend two colors together 50/50 but taking into account their alpha values.
//
PixelColor
blendColors(const PixelColor &pc1, const PixelColor &pc2) {
    float weight = 0.5f;

    static const PixelColor             WHITE = { UT_Vector3(1.0, 1.0, 1.0), 1.0f };

    UT_Vector4 c1(pc1.r, pc1.g, pc1.b, pc1.a);
    UT_Vector4 c2(pc2.r, pc2.g, pc2.b, pc2.a);
    
    // Pre-multiply by the weight of alpha
    float r1 = c1.x() * c1.w();
    float g1 = c1.y() * c1.w();
    float b1 = c1.z() * c1.w();
    
    float r2 = c2.x() * c2.w();
    float g2 = c2.y() * c2.w();
    float b2 = c2.z() * c2.w();
    
    // Mix Alpha
    float outA = c1.w() + weight * (c2.w() - c1.w());
    
    // Mix RGB and Un-multiply
    UT_Vector4 result;
    if (outA > 0.0001f) {
        result.x() = ((r1 * 0.5f) + (r2 * 0.5f)) / outA;
        result.y() = ((g1 * 0.5f) + (g2 * 0.5f)) / outA;
        result.z() = ((b1 * 0.5f) + (b2 * 0.5f)) / outA;
    } else {
        result.assign(0, 0, 0); // Completely transparent
    }

    returnColor.rgb = result; // Automatically converts first 3 fields to a UT_Vector3
    returnColor.a = outA;
    
    return returnColor;
}
*/

PixelColor
blend3mfLayer(const PixelColor &accumulated, const PixelColor &newLayer) {
    // According to 3MF Spec:
    // accumulatedColor.rgb = newLayer.rgb * newLayer.a + accumulatedColor.rgb * (1 – newLayer.a)
    // accumulatedColor.a = newLayer.a + accumulatedColor.a * (1 – newLayer.a)

    float invA = (1.0f - newLayer.a);

    PixelColor result;
    result.rgb[0] = (newLayer.rgb[0] * newLayer.a) + (accumulated.rgb[0] * invA);
    result.rgb[1] = (newLayer.rgb[1] * newLayer.a) + (accumulated.rgb[1] * invA);
    result.rgb[2] = (newLayer.rgb[2] * newLayer.a) + (accumulated.rgb[2] * invA);
    result.a = newLayer.a + (accumulated.a * invA);

    return result;
}


//
// Template function to print the contents of an unordered multimap dictionary.
// XXX Do we still need this?
//
template <typename K, typename V>
void
printMultiMap(const std::unordered_multimap<K, V>& map, const std::string& name, bool debug) {
    if (!debug) {
        return;
    }
    LOG_DEBUG(debug, std::endl);
    LOG_DEBUG(debug, "--- Contents of MultiMap: " << name << " ---");
    std::stringstream st;
    st << '{' << std::endl;
    for (const auto& pair : map) {
        // This relies on the operator << being defined for both K and V.
        st << "  Key: " << pair.first 
                  << " | Value: " << pair.second 
                  << std::endl;
    }
    st << '}' << std::endl;
    std::string output = st.str();
    LOG_DEBUG(debug, output);
}


// Use a single template parameter for the whole Map type
template <typename T>
void printMap(const T& map, const std::string& name, bool debug) {
    if (!debug) {
        return; // Optimization: don't even build the string if debug is off
    }
    LOG_DEBUG(debug, std::endl);
    LOG_DEBUG(debug, "--- Contents of Map: " << name << " ---");
    std::stringstream st;
    st << '{' << std::endl;
    
    // This loop works for both std::map and std::unordered_map
    // because they both yield "pairs" during iteration.
    for (const auto& pair : map) {
        st << "  Key: " << pair.first 
           << " | Value: " << pair.second 
           << std::endl;
    }
    
    st << '}' << std::endl;
    LOG_DEBUG(debug, st.str());
}


// The object map includes ObjectData, so we have to give it its own print routine
void printObjectMap(const UT_Map<int, ObjectData*>& map, const std::string& name, bool debug) {
    if (!debug) {
        return;
    }
    std::stringstream st;
    st << "--- Contents of Map: " << name << " ---" << std::endl;
    st << "{" << std::endl;

    for (auto it = map.begin(); it != map.end(); ++it) {
        int id = it->first;
        ObjectData* data = it->second;

        st << "  Key (ID): " << id;
        
        if (data) {
            st << " | Color: " << data->defaultColor;
            st << " | Group: " << data->defaultColorGroup;
        } else {
            st << " | Value: NULLPTR";
        }
        st << std::endl;
    }

    st << "}" << std::endl;
    LOG_DEBUG(debug, st.str());
}


//
// Clear and reset class data structures. Do not destroy any existing subnet here, as this can cause crashes.
// If a user closes HOudini or deletes a part of a network, Houdini chooses the order in which nodes are
// destoryed. So a destroy in the destructor could try to destroy a node Houdini has already destroyed.
// I think it's okay to leave the subnet even if the read SOP is removed by the user. They can remove the
// subnet too if they wish. Instead, the subnet is removed in the read() callback.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::clearData() {
    LOG_DEBUG(this->debug, "Entering clearData.");

    for (auto it = this->objectDict.begin(); it != this->objectDict.end(); ++it) {
        // it->first is the int (ID)
        // it->second is the ObjectData*
        ObjectData* data = it->second; 
        if (data) {
            // Clear the handle so it releases the GU_Detail
            data->objGdpHandle.clear(); 
            
            // Delete the struct container I created with 'new'
            delete data;
        }
    }

    // Might have to do a model_doc.Cear() if I keep the model open across read/cookMySop XXXXX

    this->objectDict.clear();
    this->colorDict.clear();
    this->basematDict.clear();
    this->baseAttrGdp = nullptr;
    this->layerAttrGdp = nullptr;
    this->layers_h.clear();
    this->layerAttrs.clear();
    this->previewUV_h.clear();
    this->baseName_h.clear();
    this->baseColor_h.clear();
    this->texture2dgroupDict.clear();
    this->multiDict.clear();
    this->vertexDict.clear();
    //this->pointDict.clear();
    this->textureModifyUVsDict.clear();
    this->textureFilesDict.clear();
    //this->texturePid2IdDict.clear();
    this->shaderDict.clear();
    this->opaqueShaderDict.clear();
    this->buildItems.clear();
    this->image3dDict.clear();
    this->functionDict.clear();
    this->volumeDataDict.clear();
    this->baseMaterialDict.clear();

    this->scale_factor = 1.0f; // Read from 3mf file, so needs to be reset
    this->hasColor = false;
    this->hasTexture = false;
    this->hasBase = false;
    this->hasMulti = false;
    this->hasComp = false;
    this->compositeIds.clear();
    this->matnetMade = false;
    this->componentIds.clear();
    this->overrideMade = false;
    this->currentModelPart.clear();
    this->oldSaveColorsDecoded = false;
    this->unsupportedExtensions.clear();
    this->readWarnings.clear();

    this->importedTitle.clear();
    this->importedDescription.clear();
    this->importedDesigner.clear();
    this->importedApplication.clear();
    this->importedCopyright.clear();
    this->importedModificationDate.clear();
    this->importedLicenseTerms.clear();
    this->importedRating.clear();
    this->importedCreationDate.clear();

    LOG_DEBUG(this->debug, "Exiting clearData");

    return ErrorCode::SUCCESS;
}


//
// Get the semantic pieces of the file name for a texture.
//
void
getFileInfo(std::string path, std::string &dir, std::string &stem, std::string &suffix) {
    LOG_DEBUG(false, "Entering getFileInfo.");
    
    // Set up pieces we'll use if we need to create a new texture file.
    LOG_DEBUG(false, "Entering with path = " << path);

    // Create a std::filesystem::path object from the string
    std::filesystem::path full_path(path);

    // Split into path and filename
    std::filesystem::path dir_path = full_path.parent_path();
    std::filesystem::path file_name_with_ext = full_path.filename();

    // As std::string -- Do I need this?
    dir = dir_path.string();
    std::string file = file_name_with_ext.string();

    // Get the base name (stem)
    std::filesystem::path file_name_only = full_path.stem();

    // Get the extension (suffix, including the dot)
    std::filesystem::path suffix_with_dot = full_path.extension();

    // Convert the results back to std::string if needed
    stem = file_name_only.string();  // "my_texture"
    suffix = suffix_with_dot.string();  // ".png"

    LOG_DEBUG(false, "Exiting getFileInfo");

    return;
}


//
// If the texture at path is grayscale (1 channel) or grayscale plus alpha (2 channels), write an RGB or RGBA
// PNG copy beside it, and put the copy's path in newPath. Renderers don't all read 1- and 2-channel images
// the same way (Houdini, for one, misreads gray-plus-alpha PNGs), but every one reads RGB and RGBA alike.
// Images with 3 or 4 channels are left alone, with newPath set to path. Always PNG, so nothing is lost.
// Returns true for success.
//
bool
expandGrayTexture(const std::string &path, std::string &newPath, bool debug) {
    newPath = path;
    int width, height, numChannels;
    if (!stbi_info(path.c_str(), &width, &height, &numChannels)) {
        std::cerr << "Error: couldn't read texture " << path << std::endl;
        return false;
    }
    if (numChannels >= 3) {
        return true;
    }
    int outChannels = (numChannels == 2) ? 4 : 3;
    unsigned char *data = stbi_load(path.c_str(), &width, &height, &numChannels, outChannels);
    if (!data) {
        std::cerr << "Error: couldn't read texture " << path << std::endl;
        return false;
    }
    std::string dir;
    std::string stem;
    std::string suffix;
    getFileInfo(path, dir, stem, suffix);
    std::string expandedPath = dir + "/" + stem + (outChannels == 4 ? "-rgba" : "-rgb") + ".png";
    int success = stbi_write_png(expandedPath.c_str(), width, height, outChannels, data, width * outChannels);
    stbi_image_free(data);
    if (!success) {
        std::cerr << "Error: couldn't write a new version of texture " << stem << suffix << " to: " << expandedPath
            << std::endl;
        return false;
    }
    LOG_DEBUG(debug, "Expanded grayscale texture " << path << " to " << expandedPath);
    newPath = expandedPath;
    return true;
}


//
// Write out a new or revised texture file.
// Should I use jpg quality of 100 or leave it at 90? XXX
// Returns true for success.
//
bool
writeNewTexture(std::string dir, std::string stem, std::string suffix, std::string addition,
    int width, int height, int numChannels, unsigned char* imagePtr, int rowStride, std::string &newPath, bool debug) {

    LOG_DEBUG(debug, "Entering writeNewTexture with dir " + dir + " and addition " + addition + " width "
        + std::to_string(width) + " height " + std::to_string(height) + " rowStride " + std::to_string(rowStride));

    std::string newFilePath;    
    int success = 0;
    // 4 channels is RGBA and 2 is gray + alpha. Both have alpha, so both need png.
    if (numChannels == 4 || numChannels == 2) {
        if (strcmp(suffix.c_str(), ".png") != 0 && strcmp(suffix.c_str(), ".PNG") != 0) {
            std::cerr << "Warning: changing texture " + stem + suffix + " from " + suffix
                + " to .png to accommodate alpha channel (new file " + stem + addition + ".png)." << std::endl;
        }
        // create name of new texture file
        newFilePath = dir + "/" + stem + addition + ".png";
        // Use stbi_write_png for RGBA (handles alpha)
        success = stbi_write_png(newFilePath.c_str(), width, height, numChannels, imagePtr, rowStride);
    } else {
        if (strcmp(suffix.c_str(), ".jpg") != 0 && strcmp(suffix.c_str(), ".JPG") != 0 && strcmp(suffix.c_str(), ".jpeg") != 0
            && strcmp(suffix.c_str(), ".JPEG") != 0) {
            std::cerr << "Warning: changing texture " + stem + suffix + " from " + suffix
                + " to .jpg since we lack an alpha channel and this gives us more compression (new file "
                + stem + addition + ".jpg)." << std::endl;
        }
        // create name of new texture file
        newFilePath = dir + "/" + stem + addition + ".jpg";
        // Use stbi_write_jpg for RGB (if numChannels=3)
        success = stbi_write_jpg(newFilePath.c_str(), width, height, numChannels, imagePtr, 90); // 90 is jpg quality
    }

    if (!success) {
        std::cerr << "Error: couldn't write a new version of texture " << stem << suffix << " to: " << newFilePath
            << std::endl;
        return false;
    }
    newPath = newFilePath;

    LOG_DEBUG(debug, "Exiting writeNewTexture");

    return true;
}


//
// Write out a version of a texture with opaque alpha.
//
bool
writeOpaqueTexture(std::string dir, std::string stem, std::string suffix, std::string addition,
    int width, int height, int numChannels, unsigned char* imagePtr, int rowStride, std::string &newPath, bool debug) {

    LOG_DEBUG(debug, "Entering writeOpaqueTexture with dir " + dir + " and addition " + addition + " width "
        + std::to_string(width) + " height " + std::to_string(height) + " rowStride " + std::to_string(rowStride));

    std::string newFilePath;    
    int success = 0;
    // 4 channels is RGBA and 2 is gray + alpha. Both have alpha, so both need png.
    if (numChannels == 4 || numChannels == 2) {
        if (strcmp(suffix.c_str(), ".png") != 0 && strcmp(suffix.c_str(), ".PNG") != 0) {
            std::cerr << "Warning: changing texture " + stem + suffix + " from " + suffix
                + " to .png to accommodate alpha channel (new file " + stem + addition + ".png)." << std::endl;
        }
        // create name of new texture file
        newFilePath = dir + "/" + stem + addition + ".png";
        // Use stbi_write_png for RGBA (handles alpha)
        success = stbi_write_png(newFilePath.c_str(), width, height, numChannels, imagePtr, rowStride);
    } else {
        if (strcmp(suffix.c_str(), ".jpg") != 0 && strcmp(suffix.c_str(), ".JPG") != 0 && strcmp(suffix.c_str(), ".jpeg") != 0
            && strcmp(suffix.c_str(), ".JPEG") != 0) {
            std::cerr << "Warning: changing texture " + stem + suffix + " from " + suffix
                + " to .jpg since we lack an alpha channel and this gives us more compression (new file "
                + stem + addition + ".jpg)." << std::endl;
        }
        // create name of new texture file
        newFilePath = dir + "/" + stem + addition + ".jpg";
        // Use stbi_write_jpg for RGB (if numChannels=3)
        success = stbi_write_jpg(newFilePath.c_str(), width, height, numChannels, imagePtr, 90); // 90 is jpg quality
    }

    if (!success) {
        std::cerr << "Error: couldn't write a new version of texture " << stem << suffix << " to: " << newFilePath
            << std::endl;
        return false;
    }
    newPath = newFilePath;

    LOG_DEBUG(debug, "Exiting writeOpaqueTexture");

    return true;
}



//
// Convert texture to a 2-way tiling mirrored in both U and V and write it to
// a new texture file. In stbi, the top left corner of the image is (0,0). In Houdini, it is
// the bottom left corner that is (0,0). Because the memory storage order is inverted relative to the
// display system's Y-axis interpretation, the image appears upside down if mapped directly. So we
// put the original textfile image in the lower-left of the new textfile image, and this will then come
// out inverted and in the upper left on the display, which is what we want.
//
// Remember that a "vertical flip" means mirrored across the horizontal axis, and vice versa.
//
// Returns true for success.
//
bool
textureMirrorMirror(unsigned char* originalData, int width, int height, int numChannels,
    std::string dir, std::string stem, std::string suffix, std::string &usePath, bool debug) {

    LOG_DEBUG(debug, "Entering textureMirrorMirror with width " << width << " height " << height
        << " numChannels " << numChannels << " dir " << dir << " stem " << stem << " suffix " << suffix);

    // For new image buffer
    int newWidth = width * 2;
    int newHeight = height * 2;
    int pixelBytes = numChannels; // Bytes per pixel (3 for RGB, 4 for RGBA)
    int rowStrideOrig = width * pixelBytes;
    int rowStrideNew = newWidth * pixelBytes;

    // Allocate memory
    std::vector<unsigned char> newData(newWidth * newHeight * numChannels);

    // Ptr to start of new buffer
    unsigned char* newImagePtr = newData.data();

    for (int y = 0; y < height; ++y) {
        // Pointers for the row in the original image (originalRow) and its vertical flip (mirrorVRow).
        // We are working our way from top row to bottom row of the original image. For mirrorVRow, we
        // are working our way from the bottom row of the original image upwards.
        const unsigned char* originalRow = originalData + (y * rowStrideOrig);
        const unsigned char* mirrorVRow = originalData + ((height - 1 - y) * rowStrideOrig);

        // Pointers for the corresponding rows in the new 2x2 image -- where we'll place the rows
        // we're copying. So newRowTop is the place for originalRow to be copied to in the upper left
        // quadrant, and newBottomRow will be the row in the lower left quadrant. (We add height to y to
        // move it to the lower quadrant.)
        unsigned char* newRowTop = newImagePtr + (y * rowStrideNew);
        unsigned char* newRowBottom = newImagePtr + ((height + y) * rowStrideNew);

        // Paste original image in lower left
        // Copy original_row into the left half of the bottom section of the new image
        std::memcpy(newRowBottom, originalRow, rowStrideOrig);

        // Paste vertically mirrored image in upper left. 
        // Copy mirrorVRow (original image's V-flip) into the left half of the top section
        std::memcpy(newRowTop, mirrorVRow, rowStrideOrig);

        // Paste horizontally mirrored image in lower right
        // Manually copy the original row in reverse order (horizontal flip)
        unsigned char* q2Start = newRowBottom + rowStrideOrig;
        for (int x = 0; x < width; ++x) {
            std::memcpy(q2Start + (width - 1 - x) * pixelBytes, originalRow + x * pixelBytes, pixelBytes);
        }
        
        // Paste doubly mirrored image in upper right (doubly mirrored, v interted)
        // Manually copy the V-flipped row (mirrorVRow) in reverse order (horizontal flip)
        unsigned char* q4Start = newRowTop + rowStrideOrig;
        for (int x = 0; x < width; ++x) {
            std::memcpy(q4Start + (width - 1 - x) * pixelBytes, mirrorVRow + x * pixelBytes, pixelBytes);
        }
    }

    if (!writeNewTexture(dir, stem, suffix, "-mirroredUV", newWidth, newHeight, numChannels, newImagePtr, rowStrideNew,
        usePath, debug)) {
        std::cerr << "Error writing double-mirrored image to: " << usePath << std::endl;
        return false;
    }
    LOG_DEBUG(debug, "Usepath is now " << usePath);

    return true;
}


//
// Convert texture to a 1-way tiling mirrored in U and write it to
// a new texture file
// Returns true for success.
//
bool
textureMirrorWrap(unsigned char* originalData, int width, int height, int numChannels,
    std::string dir, std::string stem, std::string suffix, std::string &usePath, bool debug) {
    // For new image buffer
    int newWidth = width * 2;
    int newHeight = height;
    int pixelBytes = numChannels; // Bytes per pixel (3 for RGB, 4 for RGBA)
    int rowStrideOrig = width * pixelBytes;
    int rowStrideNew = newWidth * pixelBytes;

    LOG_DEBUG(debug, "Entering textureMirrorWrap");
    // Allocate memory
    std::vector<unsigned char> newData(newWidth * newHeight * numChannels);

    // Ptr to start of new buffer
    unsigned char* newImagePtr = newData.data();

    // Do the mirroring. In Houdini v=0 is the bottom. In the new image v=0 is the top.

    for (int y = 0; y < height; ++y) {
        // Pointer for the current row in the original image (originalRow)
        const unsigned char* originalRow = originalData + (y * rowStrideOrig);

        // Pointer for the current row in the new 2x1 image
        unsigned char* newRow = newImagePtr + (y * rowStrideNew);

        // Paste original image on left
        // Copy original_row into the left half of the new row
        std::memcpy(newRow, originalRow, rowStrideOrig);

        // Paste horizontally mirrored image on right
        unsigned char* mirroredStart = newRow + rowStrideOrig;

        // Manually copy the pixels in reverse horizontal order
        for (int x = 0; x < width; ++x) {
            // Read pixel from originalRow at x, write to mirroredStart at (width - 1 - x)
            std::memcpy(mirroredStart + (width - 1 - x) * pixelBytes, originalRow + x * pixelBytes, pixelBytes);
        }
    }
    if (!writeNewTexture(dir, stem, suffix, "-mirroredU", newWidth, newHeight, numChannels, newImagePtr, rowStrideNew,
        usePath, debug)) {
        std::cerr << "Error writing U-mirrored image to: " << usePath << std::endl;
        return false;
    }
    LOG_DEBUG(debug, "Exiting textureMirrorWrap");

    return true;
}


//
// Convert texture to a 1-way tiling mirrored in V and write it to
// a new texture file
// Returns true for success.
//
bool
textureWrapMirror(unsigned char* originalData, int width, int height, int numChannels,
    std::string dir, std::string stem, std::string suffix, std::string &usePath, bool debug) {
    // For new image buffer
    int newWidth = width;
    int newHeight = height * 2;
    int pixelBytes = numChannels; // Bytes per pixel (3 for RGB, 4 for RGBA)
    int rowStride = width * pixelBytes;

    LOG_DEBUG(debug, "Entering textureWrapMirror");
    // Allocate memory
    std::vector<unsigned char> newData(newWidth * newHeight * numChannels);

    // Ptr to start of new buffer
    unsigned char* newImagePtr = newData.data();
    int vPasteStartRow = height;

    // Do the mirroring. In Houdini v=0 is the bottom. In the new image v=0 is the top.

    for (int y = 0; y < height; ++y) {
        // Pointer for the row in the original image (originalRow) used for bottom half
        const unsigned char* originalRow = originalData + (y * rowStride);

        // Vertically mirrored row: row (height - 1 - y) of the original image (used for top half)
        const unsigned char* mirrorVRow = originalData + ((height - 1 - y) * rowStride);

        // Paste original image on bottom (v=0 to v-1 range) which is height to newHeight -1 in the buffer.
        unsigned char* newRowBottom = newImagePtr + ((vPasteStartRow + y) * rowStride);
        std::memcpy(newRowBottom, originalRow, rowStride);

        // Paste vertically mirrored image on top
        unsigned char* newRowTop = newImagePtr + (y * rowStride);
        std::memcpy(newRowTop, mirrorVRow, rowStride);
    }

    if (!writeNewTexture(dir, stem, suffix, "-mirroredV", newWidth, newHeight, numChannels, newImagePtr, rowStride,
        usePath, debug)) {
        std::cerr << "Error writing V-mirrored image to: " << usePath << std::endl;
        return false;
    }
    LOG_DEBUG(debug, "Exiting textureWrapMirror");

    return true;
}


//
// Set up the machinery for reading in models that have textures or multi-properties. This gets us as far as
// having a subnet with a matnet inside it.
// If we later decide this has to be done in the read() function and not in a node that gets recooked, then
// I'll need a SOP_Read3mf *me parameter. For now, I'll just assume "this".
//
void
SOP_Read3mf::matnetSetup() {
    LOG_DEBUG(this->debug, "Entering matnetSetup");

    // The first time through we need to create the machinery to use textures or multi-properties.
    // We put all of this inside a utility subnet.
    // We create the subnet with name from our node name, which will make it
    // unique if another 3mf reader node has also been instantiated.
    // After creating the utility subnet, we put down a matnet in it.

    // Get the absolute path of the current SOP
    UT_String ourFullPath; // Full path to our node
    this->getFullPath(ourFullPath);
    LOG_DEBUG(this->debug, "Full path to our node is " << ourFullPath);
    UT_String parentPath, ourName;
    ourFullPath.splitPath(parentPath, ourName); // Split fullPath into parent path and our node name

    // Tidy up the concatenation using std::string. It seems .buffer() is the HDK way to get the const char*
    std::string ourNameStr(ourName.buffer());
    std::string parentPathStr(parentPath.buffer());

    // Since our node must have a unique name, this ensures the subnet does too
    std::string subnetNameStr = ourNameStr + "_subnet";
    LOG_DEBUG(this->debug, "Unique name for subnet node: " << subnetNameStr);

    // Ensure the path doesn't end up with double slashes if parent is "/"
    std::string fullSubnetPathStr;
    if (parentPathStr == "/") {
        fullSubnetPathStr = "/" + subnetNameStr;
    } else {
        fullSubnetPathStr = parentPathStr + "/" + subnetNameStr;
    }

    // Assign back to UT_String members -- subnetPath is just for debugging really
    //this->subnetPath = fullSubnetPathStr.c_str();
    this->subnetPath.harden(fullSubnetPathStr.c_str()); // the subnetPath was getting lost across read callbacks.

    LOG_DEBUG(this->debug, "Parent: " << parentPath);
    LOG_DEBUG(this->debug, "Subnet Path: " << this->subnetPath);

    std::string script;
    script += "import hou\n";

    // Find or create the parent and subnet
    script += "parent = hou.node('" + parentPathStr + "')\n";
    script += "readNode = parent.node('" + std::string(this->getName()) + "')\n";
    script += "subnet = parent.node('" + subnetNameStr + "') or parent.createNode('subnet', '" + subnetNameStr + "')\n";
    script += "subnet.setPosition(readNode.position() + hou.Vector2(2, 0))\n";

    // Find or create the material network
    script += "matnet = subnet.node('3mf_materials') or subnet.createNode('matnet', '3mf_materials')\n";
    // Marks the shaders Read3mf makes (all of them are in here) as previews of the layers attributes, so Save3mf
    // knows a triangle's shader is no reason to warn that its layers win (Save3mf: isReadPreview())
    script += "matnet.setUserData('palace3d_preview', '1')\n";
    script += "matnetStr = matnet.path()\n";
    script += "hou.hscript('glcache -m 5000')\n";

    LOG_DEBUG(this->debug, "We now have script of \n" << script);

    PY_InterpreterAutoLock pyLock;
    LOG_DEBUG(this->debug, "Got autoLock");
    // Execute the final script
    PYrunPythonStatements(script.c_str());
    LOG_DEBUG(this->debug, "Returned from python execution.");

    /*
    // If the script had an IndentationError, this will print it to the terminal
    if (PyErr_Occurred()) {
        PyErr_Print(); 
        PyErr_Clear();
    }
    */

    UT_String matnetPath;

    // Use the PY_ prefix for the import
    PY_AutoObject main_module(PY_PyImport_ImportModule("__main__"));
    LOG_DEBUG(this->debug, "Did PyAutoObject");

    if (main_module) {
        // Use .operator->() as it is the most compatible way to get the PyObject*
        PY_PyObject *dict = PY_PyModule_GetDict(main_module.operator->());
        LOG_DEBUG(this->debug, "Did dict");
        PY_PyObject *py_val = PY_PyDict_GetItemString(dict, "matnetStr");
        LOG_DEBUG(this->debug, "Did py_val");

        if (py_val) {
            LOG_DEBUG(this->debug, "py_val is valid");
            // Try the alias that usually exists in all HDK versions:
            const char *path_cstr = PY_PyString_AsString(py_val);        
            if (path_cstr) {
                LOG_DEBUG(this->debug, "Got path_cstr " << path_cstr);
                matnetPath = path_cstr;
            } else {
                LOG_DEBUG(this->debug, "py_val exists but could not be converted to string!");
            }
        } else {
            LOG_DEBUG(this->debug, "py_val is NULL - 'matnet' not found in __main__ dict");
        }
    }

    if (!matnetPath.isstring()) {
        std::cerr << "matnetPath created in python is not safe to use." << std::endl;
        return;
    }
    this->matnetPath = matnetPath;
    this->matnetPath.harden();
    LOG_DEBUG(this->debug, "We got matnet from python of " << matnetPath);

/*
    this->shaderNode = fullSubnetPathStr + "/3mf_materials/master_3mf_shader";
    // Find the node
    OP_Node* shaderNode = OPgetDirector()->findNode(this->shaderNode);
    if (!shaderNode) {
        // This is the only way I can figure out to show there was an error in the callback itself.
        PYrunPythonStatements("import hou\nhou.ui.displayMessage('Failed to create shader node for potential textures.', severity=hou.severityType.Error)");
    }
    LOG_DEBUG(this->debug, "Set shaderNode path to " << this->shaderNode);
*/
    LOG_DEBUG(this->debug, "Exiting matnetSetup");
    return;
}


//
// Set up the machinery for reading in models that have textures. We have already set up one matnet.
// Now we need a principled shader that gets used for all the textures with an override using each texture's name when
// we come to it.
//
void
SOP_Read3mf::matnetOverrideSetup() {
    LOG_DEBUG(this->debug, "Entering matnetOverrideSetup");

    LOG_DEBUG(this->debug, "We have matnet path of " << this->matnetPath.buffer());

    std::string script;
    script += "import hou\n";

    // Find the matnet
    script += "matnet = hou.node('";
    script += this->matnetPath.buffer();
    script += "')\n";
    script += "if matnet:\n";
    // Find or Create the shader
    script += "    shader = matnet.node('master_3mf_shader') or matnet.createNode('principledshader', 'master_3mf_shader')\n";
    script += "    \n";
    // Set parameters for the material texture override
    script += "    shader.setParms({\n";
    script += "        'basecolor_useTexture': 1,\n"; // Enables the texture slot
    script += "        'basecolorr': 1.0,\n";        // White base color (1.0 multiplier)
    script += "        'basecolorg': 1.0,\n";
    script += "        'basecolorb': 1.0\n";
    script += "    })\n";
    script += "    \n";
    // Visual polish and a note for the user
    script += "    shader.setColor(hou.Color((0.0, 0.4, 0.4)))\n"; // Teal node color
    script += "    shader.setComment('3MF Master Shader: Driven by material_override attribute.')\n";
    script += "    shader.setGenericFlag(hou.nodeFlag.DisplayComment, True)\n";
    script += "    \n";
    // Organization and viewport nudge -- does that matter? XXX
    script += "    matnet.layoutChildren()\n";
    script += "    hou.hscript('glcache -m 5000')\n";

    // Execute the final script
    PYrunPythonStatements(script.c_str());
    LOG_DEBUG(this->debug, "Back from executing python");

    this->shaderPath = this->matnetPath;
    this->shaderPath += "/master_3mf_shader";
    this->shaderPath.harden();
    LOG_DEBUG(this->debug, "Created shader path of " << this->shaderPath.buffer());
    // Find the node
    OP_Node* shaderNode = OPgetDirector()->findNode(this->shaderPath);
    if (!shaderNode) {
        // This is the only way I can figure out to show there was an error in the callback itself.
        PYrunPythonStatements("import hou\nhou.ui.displayMessage('Failed to create shader node for potential textures.', severity=hou.severityType.Error)");
    }
    LOG_DEBUG(this->debug, "Set shaderNode path to " << this->shaderPath);
    LOG_DEBUG(this->debug, "Exiting matnetOverrideSetup");
    return;
}

//
// Take a texture and write out a new texture where all pixels have alpha 1.0f.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::makeOpaqueTexture(exint groupID, std::string texturePath, std::string& newPath) {
    int width, height, channels;
    std::string dir;
    std::string stem;
    std::string suffix;

    LOG_DEBUG(this->debug, "Entering makeOpaqueTexture");

    LOG_DEBUG(this->debug, "groupID: " << groupID << ", texturePath: " << texturePath);
    
    // Do we have to create the file first?
    if (!texture2dgroupDict[groupID].opaquePath) { // We already know the texture dict has an entry for this groupID
        getFileInfo(texturePath, dir, stem, suffix);

        // Load the image but forcing 4 channels to ensure we have an alpha channel
        unsigned char* data = stbi_load(texturePath.c_str(), &width, &height, &channels, 4);

        if (data == nullptr) {
            std::cerr << "Error: Failed to load image for changing alpha to 1.0" << std::endl;
            return ErrorCode::OTHER;
        }

        // Iterate through pixels and set Alpha to 255 (fully opaque)
        // The data is arranged as [R, G, B, A, R, G, B, A...]
        int pixel_count = width * height;
        for (int i = 0; i < pixel_count; i++) {
            // The alpha channel is at index (i * 4) + 3
            data[i * 4 + 3] = 255; 
        }

        if (!writeNewTexture(dir, stem, ".png", "Opaque", width, height, 4, data, width * 4, newPath, this->debug)) {
            std::cerr << "Error: Unable to write out opaque texture file" << std::endl;
            stbi_image_free(data);
            return ErrorCode::OTHER;
        }
        stbi_image_free(data);
        texture2dgroupDict[groupID].opaquePath = newPath;
        
        LOG_DEBUG(this->debug, "Rewrote texture " <<  " as opaque texture " << newPath);
    } else {
        newPath = texture2dgroupDict[groupID].opaquePath; // There already is one, so use it
    }
    LOG_DEBUG(this->debug, "newPath is " << newPath);
    LOG_DEBUG(this->debug, "Exiting makeOpaqueTexture");

    return ErrorCode::SUCCESS;
}


//
// Set the color attributes on the vertices of a triangle.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::setColorAttrs(GU_Detail* objGdp, const int groupID, const PixelColor& defaultColor, const std::vector<PixelColor>* colorArray,
    bool opaque, const bool useBase, const std::vector<PixelColor>* basematArray,
    GU_PrimPoly *poly, const int p1, const int p2, const int p3, GA_RWHandleV3& Cd_h, GA_RWHandleF& alpha_h) {
    LOG_DEBUG(this->debug, "Entering setColorAttrs");
    // The pindices choose a color for this point

    if (this->debug) {
        if (!useBase) {
            LOG_DEBUG(true, "We have groupID " << groupID << ", useBase " << useBase);
            if (!colorArray) {
                LOG_DEBUG(true, "colorArray is NULL");
            } else {
                LOG_DEBUG(true, "colorArray size: " << colorArray->size());
                LOG_DEBUG(true, "Contents: " << *colorArray); 
            }
        } else {
            LOG_DEBUG(true, "We have groupID " << groupID << ", useBase " << useBase);
            if (!basematArray) {
                LOG_DEBUG(true, "basematArray is NULL");
            } else {
                LOG_DEBUG(true, "basematArray size: " << basematArray->size());
                LOG_DEBUG(true, "Contents: " << *basematArray); 
            }
        }
        LOG_DEBUG(true, "p1: " << p1 << " p2: " << p2 << " p3: " << p3 << " poly: " << poly);
    }

    if (!Cd_h.isValid()) {
        std::cerr << "Color attribute handle is no longer valid" << std::endl;
        return ErrorCode::OTHER;
    }
    if (!alpha_h.isValid()) {
        std::cerr << "Alpha attribute handle is no longer valid" << std::endl;
        return ErrorCode::OTHER;
    }

    // lambda function to avoid writing this 3 times for 3 vertices
    // basematArray and colorArray should not be null given how we're called, but just in case, I check for that
    auto assign_vertex_color = [&](int local_vtx_idx, int index_p) -> bool {
        PixelColor color;
        if (groupID == -1 || index_p == -1) {
            color = defaultColor;
            LOG_DEBUG(false, "groupID and basemat -1 so assigning default color");
        } else if (useBase) {  // Check for base mat color
            if (basematArray && !basematArray->empty() && basematArray->size() >= (size_t) index_p + 1) {
                color = (*basematArray)[index_p];
                LOG_DEBUG(false, "basemat");
            } else {
                color = defaultColor;
                LOG_DEBUG(false, "basemat default");
            }
        } else {
            if (colorArray && !colorArray->empty() && colorArray->size() >= (size_t) index_p + 1) {
                color = (*colorArray)[index_p];
                LOG_DEBUG(this->debug, "color from array " << color);
            } else {
                color = defaultColor;
                LOG_DEBUG(false, "color default " << color);
            }
        }
        float alpha = color.a;
        if (opaque) {
            alpha = 1.0f;
        }
        UT_Vector3 aColor = color.rgb;
        LOG_DEBUG(this->debug, "About to get global poly vertex -- have color " << aColor << " and alpha " << alpha);
        GA_Offset global_vtx_off = poly->getVertexOffset(local_vtx_idx);
        LOG_DEBUG(this->debug, "Got global vtx offset" << global_vtx_off);


        // Verify the poly pointer isn't garbage
        if (!poly) {
            std::cerr << "Poly pointer is NULL inside setColorAttrs" << std::endl;
            return false;
        }

        // Verify the offset is actually valid for this geometry
        if (global_vtx_off < 0 || global_vtx_off >= objGdp->getVertexMap().indexSize()) {
            std::cerr << "Error: Offset " << global_vtx_off 
                      << " is out of bounds for Vertex Map size " 
                      << objGdp->getVertexMap().indexSize() << std::endl;
            std::cerr << "Total Primitives in GDP: " << objGdp->getNumPrimitives() << std::endl;
            return false;
        }

        // Check if the handle is still 'connected' to this specific gdp
        if (&Cd_h.getAttribute()->getIndexMap().getDetail() != objGdp) {
            std::cerr << "Error: Handle belongs to a different detail!" << std::endl;
            return false;
        }

        Cd_h.set(global_vtx_off, aColor);
        LOG_DEBUG(this->debug, "Did set with aColor " << aColor);
        alpha_h.set(global_vtx_off, alpha);
        LOG_DEBUG(this->debug, "Did set with alpha " << alpha);
        return true;
    };

    LOG_DEBUG(this->debug, "About to test flip and assign colors.");

    if (this->flip) { // Where to flip what is a little puzzling. It appears we need to do so again.
        if (!assign_vertex_color(0, p3) || !assign_vertex_color(1, p2) || !assign_vertex_color(2, p1)) {
            return ErrorCode::OTHER;
        }
    } else {
        if (!assign_vertex_color(0, p1) || !assign_vertex_color(1, p2) || !assign_vertex_color(2, p3)) {
            return ErrorCode::OTHER;
        }
    }

    LOG_DEBUG(this->debug, "Exiting setColorAttrs");
    return ErrorCode::SUCCESS;
}


//
// Set the coordinate/texture attributes on the vertices of a triangle. Also, if opaque is true, rewrite the texture
// with alpha=1 on all pixels. We rewrite to a new file name since the texture might be in use elsewhere where we
// want to maintain its transparency.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::setTextureAttrs(GU_Detail* objGdp, const int groupID, const std::vector<UT_Vector2>* coordArray,
    GU_PrimPoly *poly, const int p1, const int p2, const int p3, GA_RWHandleV2& UV_h) {

    LOG_DEBUG(this->debug, "Entering setTextureAttrs");

    if (this->debug) {
        LOG_DEBUG(true, "We have groupID " << groupID);
        if (!coordArray) {
            LOG_DEBUG(true, "coordArray is NULL");
        } else {
            LOG_DEBUG(true, "coordArray size: " << coordArray->size());
            LOG_DEBUG(true, "Contents: " << *coordArray); 
        }
        LOG_DEBUG(true, "p1: " << p1 << " p2: " << p2 << " p3: " << p3 << " poly: " << poly);
    }

    // UV_h sanity checks
    if (!UV_h.isValid()) {
        std::cerr << "UV attribute handle is no longer valid" << std::endl;
        return ErrorCode::OTHER;
    }

    // Check if the handle is still 'connected' to this specific gdp -- maybe can get rid of this XXXXX
    if (&UV_h.getAttribute()->getIndexMap().getDetail() != objGdp) {
        std::cerr << "Error: Handle belongs to a different detail!" << std::endl;
        return ErrorCode::OTHER;
    }

    // Verify the poly pointer isn't garbage
    if (!poly) {
        std::cerr << "Poly pointer is NULL inside setColorAttrs" << std::endl;
        return ErrorCode::OTHER;
    }
    
    /* I'm not sure I need this
    if (p1 == -1) {
        // Assign default object property: ToDo XXX
        ;
    }
    if (p2 == -1) {
        p2 = p1;
    }
    if (p3 == -1) {
        p3 = p1;
    }
    */

    // XXXXX I think I can get rid of some of the many checks done below. Mostly they were for debugging.

    // lambda function to avoid writing this 3 times for 3 vertices
    // coordArray should not be null given how we're called, but just in case, I check for that
    auto assign_vertex_coords = [&](int local_vtx_idx, int index_p) -> bool {
        UT_Vector2 coords;
        if (groupID == -1 || index_p == -1) {
            // XXXXX assign default texture: TODO
            LOG_DEBUG(true, "Warning: in setTextureAttrs, groupID and index_p -1 so should assign default but I don't do that yet");
            return false;
        }
        if (coordArray && !coordArray->empty() && coordArray->size() >= (size_t) index_p + 1) {
            coords[0] = (*coordArray)[index_p][0];
            coords[1] = (*coordArray)[index_p][1];
            LOG_DEBUG(false, "texture");
        } else {
            LOG_DEBUG(true, "Warning: in setTextureAttrs, coordArray is bad so should assign default but I don't do that yet");
            return false;
        }

        LOG_DEBUG(this->debug, "About to get global poly vertex -- have coords [" << coords[0] << ", " << coords[1]);
        GA_Offset global_vtx_off = poly->getVertexOffset(local_vtx_idx);
        LOG_DEBUG(this->debug, "Got global vtx offset" << global_vtx_off);

        // Verify the offset is actually valid for this geometry
        if (global_vtx_off < 0 || global_vtx_off >= objGdp->getVertexMap().indexSize()) {
            std::cerr << "Error: Offset " << global_vtx_off 
                      << " is out of bounds for Vertex Map size " 
                      << objGdp->getVertexMap().indexSize() << std::endl;
            std::cerr << "Total Primitives in GDP: " << objGdp->getNumPrimitives() << std::endl;
            return false;
        }

        UV_h.set(global_vtx_off, coords);
        LOG_DEBUG(this->debug, "Did set with coords " << coords);


        return true;
    };

    if (this->flip) { // Where to flip what is a little puzzling. It appears we need to do so again.
        if (!assign_vertex_coords(0, p3) || !assign_vertex_coords(1, p2) || !assign_vertex_coords(2, p1)) {
            return ErrorCode::OTHER;
        }
    } else {
        if (!assign_vertex_coords(0, p1) || !assign_vertex_coords(1, p2) || !assign_vertex_coords(2, p3)) {
            return ErrorCode::OTHER;
        }
    }
    
    LOG_DEBUG(this->debug, "Exiting setTextureAttrs");
    return ErrorCode::SUCCESS;
}



/*
 * --------------------------------------------------------------------------------
 * END OF UTILITY FUNCTIONS
 * --------------------------------------------------------------------------------
 */


//
// Constructor factory.
//
OP_Node *
SOP_Read3mf::myConstructor(OP_Network *net, const char *name, OP_Operator *op)
{
    UT_Console::initConsole(); // I maybe don't need this.
    return new SOP_Read3mf(net, name, op);
}

// Class constructor
SOP_Read3mf::SOP_Read3mf(OP_Network *net, const char *name, OP_Operator *op)
    : SOP_Node(net, name, op),  // Base class call
      loadGeometry(false)      // Initialize std::atomic memeber
{
    // This SOP does not manually manage its data IDs
    mySopFlags.setManagesDataIDs(false);
}


//
// Class destructor
//
SOP_Read3mf::~SOP_Read3mf() {
    clearData();
}


//
// Put a warning on the node if its geometry was imported with Convert sRGB on from a file written by an old
// Save3mf. Houdini clears a node's warnings at the start of every cook, so cooks that only hand back the
// geometry we already have call this again to put the warning back.
//
void
SOP_Read3mf::warnOldSaveColorsDecoded() {
    if (this->oldSaveColorsDecoded) {
        this->addWarning(SOP_MESSAGE, oldSaveWarningText(this->importedApplication).c_str());
    }
}


//
// Put a warning on the node if the file requires 3mf extensions we don't support. Like the one above, it's
// called again on cooks that only hand back the geometry we already have, since Houdini clears warnings then.
//
void
SOP_Read3mf::warnUnsupportedExtensions() {
    if (!this->unsupportedExtensions.empty()) {
        this->addWarning(SOP_MESSAGE, unsupportedExtensionsWarningText(this->unsupportedExtensions).c_str());
    }
}


//
// Record a warning found while reading the file in the read() callback, and print it to the console. Warnings
// added to the node from the callback don't last, since Houdini clears them when the node next cooks, so
// warnReadWarnings() puts them on the node during each cook. A repeated message is only kept once.
//
void
SOP_Read3mf::addReadWarning(const std::string &message) {
    for (const std::string &existing : this->readWarnings) {
        if (existing == message) {
            return;
        }
    }
    this->readWarnings.push_back(message);
    std::cerr << "Warning: " << message << std::endl;
}


//
// Put the warnings recorded by addReadWarning() on the node.
//
void
SOP_Read3mf::warnReadWarnings() {
    for (const std::string &message : this->readWarnings) {
        this->addWarning(SOP_MESSAGE, message.c_str());
    }
}


//
// Cooking SOP. The first time this is put down, nothing interesting happens. But a read callback will cause
// this sop to cook again, with a flag set to make it actually read in the 3mf model and create the geometry.
//
OP_ERROR
SOP_Read3mf::cookMySop(OP_Context &context) {
    fpreal t = context.getTime();

    // Ensure values are set to the parameters in the GUI even if a geometry isn't being read
    this->debug = this->DEBUG(t);
    this->flip = this->FLIP(t);
    this->overrideShader = this->OVERRIDE(t);
    this->convertSRGB = this->CONVERTSRGB(t);
    this->viewportPreview = this->VIEWPORTPREVIEW(t);
    this->build = this->BUILD(t);
    this->packInstances = this->PACKINSTANCES(t);
    this->maxVoxels = this->MAXVOXELS(t);
    this->geoOnly = this->GEO(t);
    this->timer = this->TIMER(t);
    this->FILENAME(this->filename, t);
    this->ASSETS(this->assets, t);

    LOG_DEBUG(this->debug, "Entering cookMySop");
    LOG_DEBUG(false, "Cook: We have " << this->gdp->getNumPoints() << " points.");

    // Atomically read the current state and set the flag to false (reset)
    // so we don't have two threads possibly trying to load the geometry
    // at the same time. That might be okay but sounds inefficient.
    bool shouldLoad = this->loadGeometry.exchange(false); 

    if (!shouldLoad) {
        // If we shouldn't load a geometry, the function exits, returning the cached geometry.
        this->warnOldSaveColorsDecoded();
        this->warnUnsupportedExtensions();
        this->warnReadWarnings();
        LOG_DEBUG(this->debug, "Exiting cookMySop with no geometry to cook");
        return error();
    }

    LOG_DEBUG(false, "Should load is " << shouldLoad);
    LOG_DEBUG(false, "We need to load the 3mf file and build the geometry.");

    // Clear/reset data structures since the last time we loaded the geometry
    // clearData(); // Doing this in read() now
    // Since we have no input, manually clear and prepare the output detail
    this->gdp->appendPoint();
    this->gdp->clearAndDestroy();

    LOG_DEBUG(false, "After destroy, we have " << this->gdp->getNumPoints() << " points.");

    // Set up our internal error reporting -- will phase this out and shift to Houdini's instead XXX
    SOP_Read3mf::ErrorCode myError = SOP_Read3mf::ErrorCode::SUCCESS;

    // Get the name of the model file.
    std::string rels_path;
    try {
        rels_path = (std::filesystem::path(this->extractFolder) / "_rels/.rels").string();
    } catch (const std::exception& e) {
        std::cerr << "Error: Path construction failed for the .rels file in the 3mf archive." << std::endl;
        this->addError(SOP_MESSAGE, "Error: Path construction failed for the .rels file in the 3mf archive.");
        return error();
    }
    LOG_DEBUG(this->debug, "The rels path is " << rels_path);

    std::string model_file;
    if (this->getModelFile(rels_path, model_file) != ErrorCode::SUCCESS) {
        std::cerr << "Error: No usable model file name in the 3mf archive." << std::endl;
        this->addError(SOP_MESSAGE, "Error: No usable model file name in the 3mf archive.");
        return error();
    }

    this->rootModelPart = model_file; // The name inside the package, for spotting references to other model files
    std::filesystem::path the_model_path = std::filesystem::path(this->extractFolder) / model_file;
    std::string the_model = the_model_path.string();
    LOG_DEBUG(this->debug, "We have the model file including path as " << the_model);

    if (this->parseModel(the_model) != ErrorCode::SUCCESS) {
        std::cerr << "Unable to parse the 3mf model file." << std::endl;
        this->addError(SOP_MESSAGE, "Unable to parse the 3mf model file.");
        return error();
    }

    // Warn if the colors we decoded came from an old Save3mf, or the file needs extensions we don't support
    // (parseModel works both out)
    this->warnOldSaveColorsDecoded();
    this->warnUnsupportedExtensions();
    this->warnReadWarnings(); // Found earlier, in the read() callback

    auto endTime = generateTimestamp();
    auto durationTime = endTime - this->start;
    auto duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(durationTime);
    long long total_ms = duration_ms.count();
    long long mins  = (total_ms / 60000);
    long long secs  = (total_ms % 60000) / 1000;
    long long msecs = (total_ms % 1000);

    LOG_DEBUG(this->debug, "\nCompleted cooking with no errors for 3mf file " << this->filename);
    UT_String timeMsg;
    timeMsg.sprintf("Elapsed Time: %02d:%02d:%03d (m:s:ms)", mins, secs, msecs);
    LOG_DEBUG(this->timer || this->debug, timeMsg);

    // Add time as information on the node
    if (this->timer) {
        addMessage(SOP_MESSAGE, timeMsg.buffer());
    }

    return error();
}


//
// This is the callback from a button push to read in a 3mf model from the file system.
//
// Note that a callback requires a return value of 0 to indicate failure and 1 for success.
//
// In this callback we create any subnet/matnet/shader nodes needed to support textures or
// multi-properties. Apparently it's not okay to do that inside of a cooking sop. So we do that
// here and then trigger a recook of cookMySop which will just deal with geometry.
//
/*static*/ int
SOP_Read3mf::read(void *data, int index, fpreal t, const PRM_Template *tplate) {
    // Get the node for this instance of the callback
    SOP_Read3mf *me = static_cast<SOP_Read3mf*>(data);

    if (!me) {
        std::cerr << "Error: Unable to retrieve node for this callback" << std::endl;
        return 0;
    }

    // Read the parameters fresh. cookMySop sets them too, so they match the GUI even when Read isn't pressed,
    // but a parameter changed since the last cook (say, Only Geometry just turned on) isn't seen until the
    // node cooks again, and this callback parses the file (colors, textures, multiproperties) before that.
    me->debug = me->DEBUG(t);
    me->flip = me->FLIP(t);
    me->overrideShader = me->OVERRIDE(t);
    me->build = me->BUILD(t);
    me->packInstances = me->PACKINSTANCES(t);
    me->maxVoxels = me->MAXVOXELS(t);
    me->geoOnly = me->GEO(t);
    me->timer = me->TIMER(t);
    me->FILENAME(me->filename, t);
    me->ASSETS(me->assets, t);
    me->convertSRGB = me->CONVERTSRGB(t);
    me->viewportPreview = me->VIEWPORTPREVIEW(t);
    me->start = generateTimestamp();
    me->t = t;

    LOG_DEBUG(me->debug, "Entering read"); // Can't call until we've set up debug flag.

    // Clean up any pre-existing subnet
    // Get the parent network where your SOP lives
    OP_Network *parent = me->getParent();

    // The below can be cleaned up if we switch to using a relative path for subnetPath - then we
    // use the commented out parent stuff and remove the targetParent stuff.
    // Look for the previously created subnet by name
    // ===> OR USE THE UNIQUE NODE ID instead.
    //OP_Node *oldSubnet = parent->findNode(me->subnetPath.buffer());
    LOG_DEBUG(me->debug, "We have subnetPath of " << me->subnetPath);
    // Find the subnet by the name matnetSetup() gives it (our node name + "_subnet", next to us), rather
    // than relying on subnetPath, which isn't saved with the hip file and is empty after a reload.
    UT_String ourFullPath, parentPath, ourName;
    me->getFullPath(ourFullPath);
    ourFullPath.splitPath(parentPath, ourName);
    UT_String expectedSubnetPath(UT_String::ALWAYS_DEEP, parentPath.buffer());
    if (strcmp(parentPath.buffer(), "/") != 0) {
        expectedSubnetPath += "/";
    }
    expectedSubnetPath += ourName.buffer();
    expectedSubnetPath += "_subnet";
    LOG_DEBUG(me->debug, "Looking for an old subnet at " << expectedSubnetPath);
    OP_Node *oldSubnet = me->findNode(expectedSubnetPath.buffer());

    if (oldSubnet) {
        // Now destroy it. This also recursively destroys all children (materials, etc.)
        //parent->destroyNode(oldSubnet);
        LOG_DEBUG(me->debug, "We found the subnet");
        OP_Network* targetParent = oldSubnet->getParent();
        if (targetParent) {
            LOG_DEBUG(me->debug, "We created the parent node and will now delete the subnet node");
            targetParent->destroyNode(oldSubnet);
            LOG_DEBUG(me->debug, "We think we deleted it");
        }
        
        // Clear the name/pointer
        //me->subnetPath.harden(""); 
        me->subnetPath.clear();
    }

    // Clear/reset data structures since the last time we loaded the geometry
    me->clearData();

    // Get the name of the extract folder and create it.
    if (me->assets.empty()) {
        std::cerr << "Error: The name of the folder for unpacking the 3mf file is empty." << std::endl;
        //me->addMessage(SOP_MESSAGE, "Foodle!");
        //me->addError(SOP_ERR_FILEGEO, "Error: The name of the folder for unpacking the 3mf file is empty.");
        me->addError(UT_ERROR_ABORT, "Error: The name of the folder for unpacking the 3mf file is empty.");
        LOG_DEBUG(true, "Error is " << me->error());

        return me->error();
    }
    {
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::path(me->assets), ec)
            && !std::filesystem::is_directory(std::filesystem::path(me->assets), ec)) {
            std::string msg = "Asset Folder is set to " + me->assets + ", which is a file, not a folder. Set it to a "
                "folder, such as " + std::string(SOP_Read3mf::EXTRACTFOLDER_DEFAULT) + " (the default).";
            std::cerr << "Error: " << msg << std::endl;
            me->addError(SOP_MESSAGE, msg.c_str());
            return me->error();
        }
    }

    // Each Read unpacks into a fresh folder of its own, <assets>/<node name>/read-<milliseconds>, so we never
    // overwrite a file from an earlier read. A renderer showing that earlier read may still have its textures
    // open (on Windows that blocks overwriting them), and renderers cache textures by file name, so a reused
    // name could also show a stale image. The node name keeps different Read3mf nodes apart.
    //
    // The folder is made a full path first. Texture paths are handed to shaders as they are, and a relative one
    // (such as "./read3mf_Assets", the default before 1.1.1) is resolved from the current folder of whatever program
    // opens it. The renderer runs as a program of its own and can start in a different folder from Houdini, so
    // it then can't find the textures. Files still go where they always did: a relative Asset Folder is taken
    // from Houdini's current folder, as before.
    std::string assetsFolder = me->assets;
    {
        std::error_code ec;
        std::filesystem::path absoluteAssets = std::filesystem::absolute(std::filesystem::path(me->assets), ec);
        if (!ec) {
            assetsFolder = absoluteAssets.lexically_normal().generic_string();
            while (assetsFolder.size() > 1 && assetsFolder.back() == '/') {
                assetsFolder.pop_back();
            }
        }
    }
    std::string nodeFolder = assetsFolder + "/" + me->getName().buffer();
    long long readStamp = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string readFolderName = "read-" + std::to_string(readStamp);
    me->extractFolder = nodeFolder + "/" + readFolderName;
    LOG_DEBUG(me->debug, "Extract folder is " << me->extractFolder);

    // Clear out what earlier reads left in this node's folder (including files from versions that unpacked
    // straight into it). Anything a renderer still has open can't be deleted yet; it's left for a later read.
    {
        std::error_code ec;
        std::vector<std::filesystem::path> leftovers;
        if (std::filesystem::is_directory(nodeFolder, ec)) {
            for (const auto &entry : std::filesystem::directory_iterator(nodeFolder, ec)) {
                if (entry.path().filename() != readFolderName) {
                    leftovers.push_back(entry.path());
                }
            }
        }
        for (const auto &leftover : leftovers) {
            std::filesystem::remove_all(leftover, ec);
            if (ec) {
                LOG_DEBUG(me->debug, "Couldn't remove all of " << leftover.string() << " yet: " << ec.message());
                ec.clear();
            }
        }
    }

     // Get 3mf file to import
    if (me->filename.empty()) {
        std::cerr << "Error: The filename for import is empty." << std::endl;
        //me->addError(SOP_MESSAGE, "Error: The filename for import is empty.");
        me->addError(SOP_ERR_FILEGEO, "Error: The filename for import is empty.");
        LOG_DEBUG(true, "Error is " << me->error() << " and UT_ERROR_ABORT is " << UT_ERROR_ABORT);
        return me->error();
    }
    LOG_DEBUG(me->debug, "The filename for import is " << me->filename);

    std::string suffix = ".3mf";
    if (me->filename.length() < suffix.length() || (me->filename.rfind(suffix) != me->filename.length() - suffix.length())) {
        me->filename += suffix;
    }

    // Unpack the 3mf archive
    if (unzipArchive(me->filename, me->extractFolder) != ErrorCode::SUCCESS) {
        std::cerr << "Error: Failed to unzip 3mf archive." << std::endl;
        me->addError(SOP_MESSAGE, "Error: Failed to unzip the 3mf archive.");
        return me->error();
    }
    LOG_DEBUG(false, "Finished unzipping archive.");

    // Get the name of the model file.
    std::string rels_path;
    try {
        rels_path = (std::filesystem::path(me->extractFolder) / "_rels/.rels").string();
    } catch (const std::exception& e) {
        std::cerr << "Error: Path construction failed for the .rels file in the 3mf archive." << std::endl;
        me->addError(SOP_MESSAGE, "Error: Path construction failed for the .rels file in the 3mf archive.");
        return me->error();
    }
    LOG_DEBUG(me->debug, "The rels path is " << rels_path);

    std::string model_file;
    if (me->getModelFile(rels_path, model_file) != ErrorCode::SUCCESS) {
        std::cerr << "Error: No usable model file name in the 3mf archive." << std::endl;
        me->addError(SOP_MESSAGE, "Error: No usable model file name in the 3mf archive.");
        return me->error();
    }

    me->rootModelPart = model_file; // The name inside the package, for spotting references to other model files
    std::filesystem::path the_model_path = std::filesystem::path(me->extractFolder) / model_file;
    std::string theModel = the_model_path.string();
    LOG_DEBUG(me->debug, "We have the model file including path as " << theModel);

    // Any required subnet machinery is set up in this function
    if (me->parseModelForSubnet(theModel) != ErrorCode::SUCCESS) {
        std::cerr << "Unable to parse the 3mf model file for subnet information." << std::endl;
        me->addError(SOP_MESSAGE, "Unable to parse the 3mf model file.");
        return me->error();
    }
    me->theModel = theModel;

    // Now read in the 3mf file and create the geometry
    me->loadGeometry = true; // So cookMySop knows to read the 3mf file
    me->forceRecook(); // Cause node to cook again
    LOG_DEBUG(me->debug, "Load geometry is " << me->loadGeometry);
    LOG_DEBUG(me->debug, "Our gdp is currently null? " << !me->gdp);
    LOG_DEBUG(me->debug, "In read() geoOnly is " << me->geoOnly);

    LOG_DEBUG(me->debug, "Exiting read");
    return 1;
}


//
// Get the name of the model file from the relationship file in the 3mf archive.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::getModelFile(std::string rels_path, std::string& model_file) {

    LOG_DEBUG(this->debug, "Entering getModelFile");

    XMLDocument rels_doc;

    if (rels_doc.LoadFile(rels_path.c_str()) != XML_SUCCESS) {
        std::cerr << "Error: Could not parse XML relations file " << rels_path << ": "
            << rels_doc.ErrorIDToName(rels_doc.ErrorID());
        return ErrorCode::XML_FAILURE;
    }

    // Get the root element
    XMLElement* rels_root = rels_doc.RootElement();
    if (!rels_root) {
        std::cerr << "Error: rels file is empty or missing a root element." << std::endl;
        return ErrorCode::XML_FAILURE;
    }

    // Iterate through all <Relationship> elements
    for (XMLElement* relationship_elem = rels_root->FirstChildElement("Relationship");
         relationship_elem != nullptr;
         relationship_elem = relationship_elem->NextSiblingElement("Relationship")) {
        
        // Get attributes
        const char* target_value_c = relationship_elem->Attribute("Target");
        const char* type_value_c = relationship_elem->Attribute("Type");
        
        if (!target_value_c || !type_value_c) {
            continue;
        }
        
        std::string target_value = target_value_c;
        std::string type_value = type_value_c;

        // Log the values
        LOG_DEBUG(false, "  Target: " << target_value);
        LOG_DEBUG(false, "  Type: " << type_value);
        
        // Check the type: if type_value and type_value.endswith("3dmodel")
        if (type_value.size() >= 7 && type_value.substr(type_value.size() - 7) == "3dmodel") {
            
            if (!target_value.empty()) {
                // Remove leading '/' if present
                if (target_value.front() == '/') {
                    model_file = target_value.substr(1);
                } else {
                    model_file = target_value;
                }
                break;
            }
        }
    }

    LOG_DEBUG(this->debug, "We have the model file " << model_file);
    LOG_DEBUG(this->debug, "Exiting getModelFile");

    return ErrorCode::SUCCESS;
}


//
// Report an error that stops a read, on the node and in the console.
//
void
SOP_Read3mf::readError(const std::string &message) {
    std::cerr << "Error: " << message << std::endl;
    this->addError(SOP_MESSAGE, message.c_str());
}


//
// Read the model files that the root model file refers to with the Production Extension's path attribute, on
// components or build items. (Bambu Studio, for one, writes nearly every file this way: the root model file holds
// only the build and a wrapper object, and the meshes live in files under 3D/Objects.) For each file:
//   - load it, and check it uses the same unit as the root model file,
//   - give its resources ids no other file uses (see renumberResourceIds()),
//   - and hand its <model> element to handleModel, the reading pass's own code for a model file's resources.
// The files are read before the root model file's resources, since its objects are built from theirs. Then the
// root model file's references are pointed at the new ids and their path attributes removed, so the rest of the
// pass sees one set of ids. Both passes (parseModelForSubnet() and parseModel()) call this, and the ids come out
// the same both times. Each file is let go as soon as it has been read, since one can be very large.
//
// Build sections and metadata in referenced files are ignored, as the Production Extension requires.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::processReferencedModels(tinyxml2::XMLElement *root,
                                     const std::function<ErrorCode(tinyxml2::XMLElement *)> &handleModel) {
    std::vector<std::string> parts;
    std::vector<std::string> spellings;
    collectReferencedParts(root, this->rootModelPart, parts, spellings);
    if (parts.empty()) {
        return ErrorCode::SUCCESS;
    }

    // Every path must be a valid part name, before anything is loaded
    for (const std::string &spelling : spellings) {
        std::string problem = partNameProblem(spelling);
        if (!problem.empty()) {
            this->readError("This file refers to the model file '" + spelling + "', which " + problem
                + ", so the file is invalid.");
            return ErrorCode::BAD_3MF;
        }
    }

    const char *rootUnitC = root->Attribute("unit");
    const std::string rootUnit = rootUnitC ? rootUnitC : "millimeter";

    int nextId = largestResourceId(root) + 1;
    std::unordered_map<std::string, std::unordered_map<int, int>> idMaps; // key: partKey(), value: old id -> new id

    for (const std::string &part : parts) {
        LOG_DEBUG(this->debug, "Reading the referenced model file " << part);
        const std::string relative = partRelativePath(part);
        std::filesystem::path relativePath(relative);
        const std::string diskPath = (std::filesystem::path(this->extractFolder) / relativePath).string();

        auto doc = std::make_unique<tinyxml2::XMLDocument>();
        tinyxml2::XMLError loaded = doc->LoadFile(diskPath.c_str());
        if (loaded != tinyxml2::XML_SUCCESS) {
            this->readError("Couldn't read the model file '" + part + "', which this file's objects are built from ("
                + std::string(loaded == tinyxml2::XML_ERROR_FILE_NOT_FOUND ? "it isn't in the package"
                    : doc->ErrorIDToName(loaded)) + ").");
            return ErrorCode::XML_FAILURE;
        }
        tinyxml2::XMLElement *refRoot = doc->RootElement();
        if (!refRoot || strcmp(refRoot->Name(), "model") != 0) {
            this->readError("The model file '" + part + "' has no <model> element.");
            return ErrorCode::BAD_3MF;
        }

        const char *unitC = refRoot->Attribute("unit");
        const std::string unit = unitC ? unitC : "millimeter";
        if (unit != rootUnit) {
            this->readError("The model file '" + part + "' uses the unit '" + unit + "', but the root model file uses '"
                + rootUnit + "'. Model files with different units are not currently supported.");
            return ErrorCode::BAD_3MF;
        }

        std::string renumberError;
        if (!renumberResourceIds(refRoot, part, nextId, idMaps[partKey(part)], renumberError)) {
            this->readError(renumberError);
            return ErrorCode::BAD_3MF;
        }

        // Extensions this file requires that we don't support count the same as the root model file's
        std::string unsupported = unsupportedRequiredExtensions(refRoot);
        if (!unsupported.empty() && this->unsupportedExtensions.find(unsupported) == std::string::npos) {
            this->unsupportedExtensions += (this->unsupportedExtensions.empty() ? "" : "; ") + unsupported;
        }

        this->currentModelPart = "/" + relative;
        ErrorCode err = handleModel(refRoot);
        this->currentModelPart = "/" + partRelativePath(this->rootModelPart);
        if (err != ErrorCode::SUCCESS) {
            return err;
        }
    } // doc is let go here, before the next file is loaded

    // Point the root model file's components and build items at the new ids
    auto redirect = [&](tinyxml2::XMLElement *element, const char *what) -> bool {
        std::string otherFile;
        if (!refersToOtherModelFile(element, this->rootModelPart, otherFile)) {
            return true;
        }
        int objectId = 0;
        if (element->QueryIntAttribute("objectid", &objectId) != tinyxml2::XML_SUCCESS) {
            return true; // handleComponent() and handleBuild() report a missing or bad object id
        }
        const auto &idMap = idMaps[partKey(otherFile)];
        auto it = idMap.find(objectId);
        if (it == idMap.end()) {
            this->readError(std::string("A ") + what + " refers to object " + std::to_string(objectId) + " in the model file '"
                + otherFile + "', but that file has no resource with that id.");
            return false;
        }
        element->SetAttribute("objectid", it->second);
        element->DeleteAttribute(productionPathAttributeName(element).c_str());
        return true;
    };
    if (tinyxml2::XMLElement *resources = root->FirstChildElement("resources")) {
        for (tinyxml2::XMLElement *object = resources->FirstChildElement("object"); object;
             object = object->NextSiblingElement("object")) {
            for (tinyxml2::XMLElement *components = object->FirstChildElement("components"); components;
                 components = components->NextSiblingElement("components")) {
                for (tinyxml2::XMLElement *component = components->FirstChildElement("component"); component;
                     component = component->NextSiblingElement("component")) {
                    if (!redirect(component, "component")) {
                        return ErrorCode::BAD_3MF;
                    }
                }
            }
        }
    }
    if (tinyxml2::XMLElement *build = root->FirstChildElement("build")) {
        for (tinyxml2::XMLElement *item = build->FirstChildElement("item"); item; item = item->NextSiblingElement("item")) {
            if (!redirect(item, "build item")) {
                return ErrorCode::BAD_3MF;
            }
        }
    }
    return ErrorCode::SUCCESS;
}


//
// Look through a model file for the kinds of color resources it uses, and note them in hasColor and the rest.
//
void
SOP_Read3mf::noteDecorFeatures(tinyxml2::XMLDocument *doc) {
    if (this->geoOnly) {
        return;
    }
    DecorFeatureVisitor visitor;
    doc->Accept(&visitor);
    this->hasColor = this->hasColor || visitor.hasColorGroups;
    this->hasTexture = this->hasTexture || visitor.hasTextureGroups;
    this->hasBase = this->hasBase || visitor.hasBaseMaterials;
    this->hasMulti = this->hasMulti || visitor.hasMultiProperties;
    this->hasComp = this->hasComp || visitor.hasCompositeMaterials;
    LOG_DEBUG(this->debug, "Now we have hasColor: " << this->hasColor << " hasTexture: " << this->hasTexture
        << " hasBase: " << this->hasBase << " hasMulti: " << this->hasMulti << " hasComp: " << this->hasComp);
}


//
// Create the subnet and matnet for shaders, and the override shader, once they're needed. Called again as each
// model file is read, since a referenced model file can bring the first texture or multiproperties.
//
void
SOP_Read3mf::ensureMaterialNetwork() {
    if (this->geoOnly) {
        return;
    }
    if ((this->hasTexture || this->hasMulti) && !this->matnetMade) {
        LOG_DEBUG(this->debug, "We have texture and/or multiproperties, so create the matnet");
        this->matnetSetup();
        this->matnetMade = true;
    }
    if (this->hasTexture && this->overrideShader && this->matnetMade && !this->overrideMade) {
        LOG_DEBUG(this->debug, "We have texture, so also create the override shader node");
        this->matnetOverrideSetup();
        this->overrideMade = true;
    }
}


//
// Parse the 3mf model to build the Houdini geometry.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::parseModelForSubnet(std::string the_model) {

    LOG_DEBUG(this->debug, "Entering parseModelForSubnet");
    try {
        // Load and Parse the XML
        XMLDocument model_doc;
        XMLError result = model_doc.LoadFile(the_model.c_str());
        if (result != XML_SUCCESS) {
            std::cerr << "Error: Couldn't parse 3mf XML model file: " << model_doc.ErrorIDToName(result) << std::endl;
            return ErrorCode::XML_FAILURE;
        }

        XMLElement* root = model_doc.RootElement();
        if (!root) {
             std::cerr << "Error: 3mf model file in XML file has no root element." << std::endl;
             return ErrorCode::XML_FAILURE;
        }
        
        // Root Element Tag
        std::string root_tag = root->Name(); 
        LOG_DEBUG(false, "Root Element Tag: " << root_tag);

        this->currentModelPart = "/" + partRelativePath(this->rootModelPart);

        // Check first if we need to handle color, textures, multi-properties, etc. as we progress
        this->noteDecorFeatures(&model_doc);
        this->ensureMaterialNetwork();

        // Model files this one refers to come first, since its objects are built from theirs. With Only Geometry
        // on, this pass does nothing with them, so they aren't loaded until the geometry pass.
        ErrorCode refErr = this->geoOnly ? ErrorCode::SUCCESS
            : this->processReferencedModels(root, [this](XMLElement *refRoot) {
            this->noteDecorFeatures(refRoot->GetDocument());
            this->ensureMaterialNetwork();
            XMLElement *refResources = refRoot->FirstChildElement("resources");
            if (refResources && this->handleResourcesForSubnet(refResources) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Failed to handle the resources section of a referenced model file." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            return ErrorCode::SUCCESS;
        });
        if (refErr != ErrorCode::SUCCESS) {
            return refErr;
        }

        for (XMLElement* descendant = root->FirstChildElement();
             descendant != nullptr;
             descendant = descendant->NextSiblingElement()) {
            
            std::string tag_name = descendant->Name(); 
            LOG_DEBUG(false, "We got tagname " << tag_name);
            
            if (tag_name == "resources") {
                if (this->handleResourcesForSubnet(descendant) != ErrorCode::SUCCESS) {
                    std::cerr << "Error: Failed to handle resources section of the 3mf file." << std::endl;
                    return ErrorCode::BAD_3MF;
                }
                break; // Should be only get one resources per model file. We flag an on on this in the geometry pass 
            }
        }       
    } catch (...) {
        std::cerr << "Error: An unknown, unexpected error occurred." << std::endl;
        return ErrorCode::BAD_3MF;
    }

    LOG_DEBUG(this->debug, "Exiting parseModelForSubnet");
    return ErrorCode::SUCCESS;
}


//
// Parse the 3mf model to build the Houdini geometry.
//
//
// Read Instances as Packed Primitives: give a packed primitive a 3mf transform (row vectors, translation in the last row, as
// parseTransformString() makes it). The packed primitive's point holds the translation.
//
static void
setPackedTransform(GU_Detail *gdp, GU_PrimPacked *packed, const UT_Matrix4 &m) {
    UT_Matrix3D local;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            local(row, col) = m(row, col);
        }
    }
    packed->setLocalTransform(local);
    gdp->setPos3(packed->getPointOffset(0), UT_Vector3(m(3, 0), m(3, 1), m(3, 2)));
}


//
// Read Instances as Packed Primitives: tag a packed primitive with the object it places. These are named packed_* so they
// don't collide with the object_id etc. of the primitives inside, if an Unpack SOP copies attributes down.
//
static void
tagPackedPrimitive(GU_Detail *gdp, GA_Offset prim, const ObjectData &object) {
    GA_RWHandleI(gdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "packed_object_id", 1)).set(prim, object.id);
    GA_RWHandleS(gdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "packed_mesh_name", 1)).set(prim, object.name);
}


//
// Read Instances as Packed Primitives: what a packed primitive placing an object holds. For an object with a mesh, the
// mesh itself; for an object made of components, a detail with one packed primitive per component, each
// holding that component's own contents and placed by the component's transform. Made once per object and
// shared by every packed primitive that places it. Returns an invalid handle for an object with nothing in it,
// and sets error (and returns an invalid handle) for a problem such as components that refer back to
// themselves.
//
GU_ConstDetailHandle
SOP_Read3mf::packedContentsFor(int objectID, int depth, std::string &error) {
    auto it = this->objectDict.find(objectID);
    if (it == this->objectDict.end()) {
        error = "Object " + std::to_string(objectID) + " is used but was never defined.";
        return GU_ConstDetailHandle();
    }
    ObjectData &object = *it->second;
    if (object.packedContentsMade) {
        return object.packedContents;
    }
    if (depth > 64) {
        error = "Object " + std::to_string(objectID) + " is built from components nested more than 64 levels "
            "deep, or from components that refer back to it.";
        return GU_ConstDetailHandle();
    }

    if (object.components.empty()) {
        // A mesh object. (An object holds either a mesh or components, never both.)
        const GU_Detail *mesh = object.objGdpHandle.gdp();
        if (mesh && mesh->getNumPrimitives() > 0) {
            object.packedContents = GU_ConstDetailHandle(object.objGdpHandle);
        }
    } else {
        GU_Detail *assembly = new GU_Detail();
        GU_DetailHandle assemblyHandle;
        assemblyHandle.allocateAndSet(assembly, true);
        for (const auto &[componentID, transform] : object.components) {
            GU_ConstDetailHandle child = this->packedContentsFor(componentID, depth + 1, error);
            if (!error.empty()) {
                return GU_ConstDetailHandle();
            }
            if (!child.isValid()) {
                continue;
            }
            GU_PrimPacked *packed = GU_PackedGeometry::packGeometry(*assembly, child);
            if (!packed) {
                error = "Couldn't make a packed primitive for component " + std::to_string(componentID)
                    + " of object " + std::to_string(objectID) + ".";
                return GU_ConstDetailHandle();
            }
            setPackedTransform(assembly, packed, transform);
            tagPackedPrimitive(assembly, packed->getMapOffset(), *this->objectDict[componentID]);
        }
        if (assembly->getNumPrimitives() > 0) {
            object.packedContents = GU_ConstDetailHandle(assemblyHandle);
        }
    }
    object.packedContentsMade = true;
    return object.packedContents;
}


SOP_Read3mf::ErrorCode
SOP_Read3mf::parseModel(std::string the_model) {

    LOG_DEBUG(this->debug, "Entering parseModel");
    try {
        // Load and Parse the XML
        XMLDocument model_doc;
        XMLError result = model_doc.LoadFile(the_model.c_str());
        if (result != XML_SUCCESS) {
            std::cerr << "Error: Couldn't parse 3mf XML model file: " << model_doc.ErrorIDToName(result) << std::endl;
            return ErrorCode::XML_FAILURE;
        }

        XMLElement* root = model_doc.RootElement();
        if (!root) {
             std::cerr << "Error: 3mf model file in XML file has no root element." << std::endl;
             return ErrorCode::XML_FAILURE;
        }
        
        // Root Element Tag
        std::string root_tag = root->Name(); 
        LOG_DEBUG(false, "Root Element Tag: " << root_tag);

        // A file lists the extensions it can't be read correctly without. We read it anyway, but say which
        // of them we don't support, since whatever depends on them will be missing or wrong.
        this->unsupportedExtensions = unsupportedRequiredExtensions(root);
        if (!this->unsupportedExtensions.empty()) {
            std::cerr << "Warning: " << unsupportedExtensionsWarningText(this->unsupportedExtensions) << std::endl;
        }

        // Unit Conversion and Scaling
        const char* unit_value_c = root->Attribute("unit");
        
        if (unit_value_c) {
            std::string attr_value = unit_value_c;

            if (attr_value != "millimeter") {
                LOG_DEBUG(this->debug, "This model is not using the default units of millimeters, but instead "
                    << attr_value << ". I will scale it to millimeters.");
                
                if (attr_value == "micron") {
                    this->scale_factor = 0.001f;
                } else if (attr_value == "centimeter") {
                    this->scale_factor = 10.0f;
                } else if (attr_value == "inch") {
                    this->scale_factor = 25.4f;
                } else if (attr_value == "foot") {
                    this->scale_factor = 304.8f;
                } else if (attr_value == "meter") {
                    this->scale_factor = 1000.0f;
                } else {
                    std::cerr << "Error: " << attr_value << " is not a valid unit setting for 3mf." << std::endl;
                    return ErrorCode::BAD_3MF;
                }
            }
        }

        LOG_DEBUG(this->debug, "Upon entry we have geoOnly: " << this->geoOnly << " hasColor: " << this->hasColor << " hasTexture: "
            << this->hasTexture << " hasMulti: " << this->hasMulti);

        // Model files this one refers to come first, since its objects are built from theirs
        this->currentModelPart = "/" + partRelativePath(this->rootModelPart);
        ErrorCode refErr = this->processReferencedModels(root, [this](XMLElement *refRoot) {
            XMLElement *refResources = refRoot->FirstChildElement("resources");
            if (refResources && this->handleResources(refResources) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Failed to handle the resources section of a referenced model file." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            return ErrorCode::SUCCESS;
        });
        if (refErr != ErrorCode::SUCCESS) {
            return refErr;
        }

        // Parse Top-Level Child Nodes
        int num_resources = 0;
        int num_builds = 0;
        int num_metadata = 0;
       
        for (XMLElement* descendant = root->FirstChildElement();
             descendant != nullptr;
             descendant = descendant->NextSiblingElement()) {
            
            std::string tag_name = descendant->Name(); 
            LOG_DEBUG(false, "We got tagname " << tag_name);
            
            if (tag_name == "resources") {
                num_resources++;
                if (this->handleResources(descendant) != ErrorCode::SUCCESS) {
                    std::cerr << "Error: Failed to handle resources section of the 3mf file." << std::endl;
                    return ErrorCode::BAD_3MF;
                }
            } else if (tag_name == "metadata") {
                num_metadata++;
                const char* meta_name_c = descendant->Attribute("name");
    		const char* meta_value_c = descendant->GetText();
    		std::string meta_name = meta_name_c ? meta_name_c : "";
    		std::string meta_value = meta_value_c ? meta_value_c : "";
    		LOG_DEBUG(this->debug, "Got metadata " << meta_name << " = " << meta_value);

    		if (meta_name == "Title") {
        	    this->importedTitle = meta_value;
    		} else if (meta_name == "Description") {
        	    this->importedDescription = meta_value;
    		} else if (meta_name == "Designer") {
        	    this->importedDesigner = meta_value;
    		} else if (meta_name == "Application") {
        	    this->importedApplication = meta_value;
		} else if (meta_name == "Copyright") {
		    this->importedCopyright = meta_value;
    		} else if (meta_name == "ModificationDate") {
        	    this->importedModificationDate = meta_value;
    		} else if (meta_name == "LicenseTerms") {
        	    this->importedLicenseTerms = meta_value;
    		} else if (meta_name == "Rating") {
        	    this->importedRating = meta_value;
    		} else if (meta_name == "CreationDate") {
        	    this->importedCreationDate = meta_value;
    		} else {
		    LOG_DEBUG(true, "We do not yet capture metadata of type " << meta_name);
		}
            } else if (tag_name == "build") {
                if (this->build) {
                    if (this->handleBuild(descendant) != ErrorCode::SUCCESS) {
                        std::cerr << "Error: Failed to handle build section of the 3mf file." << std::endl;
                        return ErrorCode::BAD_3MF;
                    }
                } 
                num_builds++;
            } else {
                std::cerr << "Warning: We do not yet handle the " << tag_name << " 3mf tag." << std::endl;
            }
        }       

        if (num_resources > 1) {
            std::cerr << "Error: There should only be 1 resource section in a model file, but there were "
                << num_resources << std::endl;
            return ErrorCode::BAD_3MF;
        }

        if (num_builds > 1) {
            std::cerr << "Error: There should only be 1 build section in a model file, but there were "
                << num_builds << std::endl;
            return ErrorCode::BAD_3MF;
        }
    } catch (...) {
        std::cerr << "Error: An unknown, unexpected error occurred." << std::endl;
        return ErrorCode::BAD_3MF;
    }

    // A file from a Save3mf older than 3.1 holds Cd values that were never encoded as sRGB, so decoding its
    // colors makes them darker than the originals. Only flag it when that really happened: we're reading more
    // than geometry, Convert sRGB is on, the file came from an old Save3mf, and the decode changed at least one
    // of its colors. (A file made only of channels at exactly 0 or 1 -- black, white, pure red and so on -- is
    // the same either way, so it isn't flagged.)
    this->oldSaveColorsDecoded = !this->geoOnly && this->hasColor && this->convertSRGB
        && isFromPreSRGBSave3mf(this->importedApplication)
        && anyColorChangedBySRGB(this->colorDict);
    if (this->oldSaveColorsDecoded) {
        std::cerr << "Warning: " << oldSaveWarningText(this->importedApplication) << std::endl;
    }

    // What to place: the build items, in the order the file lists them, or without build instructions, every
    // object that no other object uses as a component, once, as it is in its file. An object used as a component
    // already comes in as part of each object that uses it, so placing it on its own too would duplicate it.
    std::vector<std::pair<int, UT_Matrix4>> placements;
    if (this->build) {
        placements = this->buildItems;
    } else {
        std::vector<int> topIds;
        for (auto const& [objectID, objectData] : objectDict) {
            if (this->componentIds.count(objectID) == 0) {
                topIds.push_back(objectID);
            }
        }
        std::sort(topIds.begin(), topIds.end());
        UT_Matrix4 identity;
        identity.identity();
        for (int objectID : topIds) {
            placements.push_back({objectID, identity});
            LOG_DEBUG(false, "Without build instructions, placing object " << objectID);
        }
    }

    // Place them. Each placement's primitives are noted, so build_object_id and build_item can record which
    // object and which placement they belong to. With Read Instances as Packed Primitives, each placement is one packed
    // primitive sharing the object's geometry; otherwise a full copy of the geometry.
    struct PlacedRange { GA_Offset start; GA_Offset end; int objectID; int item; };
    std::vector<PlacedRange> placedRanges;
    UT_Matrix4 scale_matrix(this->scale_factor);
    this->gdp->clearAndDestroy();
    for (size_t item = 0; item < placements.size(); ++item) {
        const int buildID = placements[item].first;
        auto ito = objectDict.find(buildID);
        if (ito == objectDict.end() || !ito->second->objGdpHandle.isValid()) {
            std::cerr << "Error: Object ID " << buildID << " has no geometry." << std::endl;
            continue;
        }
        LOG_DEBUG(this->debug, "Placing object " << buildID << " as build item " << item);

        UT_Matrix4 finalMat(placements[item].second);
        finalMat *= scale_matrix;
        GA_Offset startPrimOff = this->gdp->getNumPrimitiveOffsets();

        if (this->packInstances) {
            std::string packError;
            GU_ConstDetailHandle contents = this->packedContentsFor(buildID, 0, packError);
            if (!packError.empty()) {
                this->readError(packError);
                return ErrorCode::BAD_3MF;
            }
            if (!contents.isValid()) {
                continue; // nothing to show, e.g. an object with no triangles
            }
            GU_PrimPacked *packed = GU_PackedGeometry::packGeometry(*this->gdp, contents);
            if (!packed) {
                this->readError("Couldn't make a packed primitive for object " + std::to_string(buildID) + ".");
                return ErrorCode::OTHER;
            }
            setPackedTransform(this->gdp, packed, finalMat);
            tagPackedPrimitive(this->gdp, packed->getMapOffset(), *ito->second);
        } else {
            const GU_Detail* sourceGdp = ito->second->objGdpHandle.gdp();
            if (!sourceGdp) {
                std::cerr << "Error: No geometry detail for an object." << std::endl;
                return ErrorCode::OTHER;
            }
            GA_Offset startOff = this->gdp->getNumPointOffsets();
            this->gdp->merge(*sourceGdp);
            GA_Offset endOff = this->gdp->getNumPointOffsets();
            LOG_DEBUG(this->debug, "Merged object " << buildID << "; transforming it");
            if (endOff > startOff) {
                // The new primitives as well as their points: a primitive with a transform of its own, such as a
                // volume, has it transformed too. (An empty GA_Range() here crashes once there's a volume.)
                GA_Range newPoints(this->gdp->getPointMap(), startOff, endOff);
                GA_Range newPrims(this->gdp->getPrimitiveMap(), startPrimOff, this->gdp->getNumPrimitiveOffsets());
                this->gdp->transform(finalMat, newPrims, newPoints, false);
            }
            LOG_DEBUG(this->debug, "Placed object " << buildID);
        }

        GA_Offset endPrimOff = this->gdp->getNumPrimitiveOffsets();
        if (endPrimOff > startPrimOff) {
            placedRanges.push_back({startPrimOff, endPrimOff, buildID, static_cast<int>(item)});
        }
    }

    // build_object_id: the object each primitive was placed as part of -- the object a build item names, or with
    // build instructions off, the top-level object placed. It differs from object_id (the object whose mesh the
    // primitive came from) for an object built from components, such as Bambu Studio's wrapper objects.
    // build_item: which placement, numbered from 0 in the order of the file's build items (or of the objects
    // placed without build instructions), so copies of one object can be told apart.
    if (!placedRanges.empty()) {
        GA_RWHandleI buildObjectIdHandle(this->gdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "build_object_id", 1));
        GA_RWHandleI buildItemHandle(this->gdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "build_item", 1));
        for (const PlacedRange &placed : placedRanges) {
            for (GA_Iterator it(GA_Range(this->gdp->getPrimitiveMap(), placed.start, placed.end)); !it.atEnd(); ++it) {
                buildObjectIdHandle.set(*it, placed.objectID);
                buildItemHandle.set(*it, placed.item);
            }
        }
    }

    // Store imported metadata as detail attributes on the resulting geometry.
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_title", 1)).set(GA_Offset(0), this->	importedTitle);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_description", 1)).set(GA_Offset(0), this->	importedDescription);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_designer", 1)).set(GA_Offset(0), this->	importedDesigner);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_application", 1)).set(GA_Offset(0), this->	importedApplication);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_copyright", 1)).set(GA_Offset(0), this->	importedCopyright);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_modificationdate", 1)).set(GA_Offset(0), 	this->importedModificationDate);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_licenseterms", 1)).set(GA_Offset(0), this->importedLicenseTerms);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_rating", 1)).set(GA_Offset(0), this->importedRating);
    GA_RWHandleS(this->gdp->addStringTuple(GA_ATTRIB_DETAIL, "in_creationdate", 1)).set(GA_Offset(0), this->importedCreationDate);

    printMap(vertexDict, "vertexDict", this->debug);
    printObjectMap(objectDict, "objectDict", this->debug);

    if (!this->geoOnly) {
        printMap(texture2dgroupDict, "texture2dgroupDict", this->debug);
        printMap(multiDict, "multiDict", this->debug);
        printMap(shaderDict, "shaderDict", this->debug);
        printMap(opaqueShaderDict, "opaqueShaderDict", this->debug);
        printMap(textureFilesDict, "textureFilesDict", this->debug);
    }

    LOG_DEBUG(this->debug, "Exiting parseModel");
    return ErrorCode::SUCCESS;
}


//
// Parse the resources part of the tree and set up Houdini data structures.
//
//
// Whether the second layer of a multiproperties group can be partly transparent anywhere the group is used.
// For a colorgroup or base material layer, checks the alpha of each entry the group's <m:multi> elements pick
// (a missing pindex means 0). For a texture layer, checks whether its image has any pixel that isn't fully
// opaque. Anything else (or anything we can't check) counts as possibly transparent.
//
bool
SOP_Read3mf::secondLayerIsPartlyTransparent(tinyxml2::XMLElement* multiproperties, int secondPid) {
    const std::vector<PixelColor>* colors = nullptr;
    auto itc = this->colorDict.find(secondPid);
    if (itc != this->colorDict.end()) {
        colors = &itc->second;
    } else {
        auto itb = this->basematDict.find(secondPid);
        if (itb != this->basematDict.end()) {
            colors = &itb->second;
        }
    }
    if (colors) {
        for (auto* multi = multiproperties->FirstChildElement("m:multi"); multi;
             multi = multi->NextSiblingElement("m:multi")) {
            int index = 0; // pindices shorter than pids are padded with 0
            const char* pindicesC = multi->Attribute("pindices");
            if (pindicesC) {
                std::istringstream pindices(pindicesC);
                int first = 0;
                int second = 0;
                if ((pindices >> first) && (pindices >> second)) {
                    index = second;
                }
            }
            if (index < 0 || index >= (int)colors->size() || (*colors)[index].a < 1.0f) {
                return true;
            }
        }
        return false;
    }

    auto itt = this->texture2dgroupDict.find(secondPid);
    if (itt != this->texture2dgroupDict.end()) {
        std::string texturePath = itt->second.texturePath.toStdString();
        int width, height, channels;
        unsigned char* data = stbi_load(texturePath.c_str(), &width, &height, &channels, 4);
        if (!data) {
            return true;
        }
        bool partlyTransparent = false;
        size_t pixelCount = (size_t)width * height;
        for (size_t p = 0; p < pixelCount; ++p) {
            if (data[p * 4 + 3] < 255) {
                partlyTransparent = true;
                break;
            }
        }
        stbi_image_free(data);
        return partlyTransparent;
    }

    return true;
}


SOP_Read3mf::ErrorCode
SOP_Read3mf::handleResourcesForSubnet(XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleResourcesForSubnet");
    ErrorCode err = ErrorCode::SUCCESS;

    // Get the first child element of 'element'
    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        if (tag_name == "object") {
            //err = handleObject(descendant); // Now doing this in handleResources()
        } else if (isVolumetricResource(tag_name_cstr)) {
            // Level sets are geometry: the geometry pass (handleResources()) reads these, or warns about them
        } else if (!this->geoOnly) { // XXXXXXX
            if (tag_name == "m:colorgroup") {
                err = handleColorgroup(descendant);
            } else if (tag_name == "m:texture2d") {
                err = handleTexture2d(descendant);
            } else if (tag_name == "m:texture2dgroup") {
                err = handleTexture2dgroup(descendant);
            } else if (tag_name == "basematerials") {
                err = handleBasematerials(descendant);
            } else if (tag_name == "m:multiproperties") {
                // blendmethods gives each layer after the first a blend of "mix" (the default) or "multiply". We
                // don't yet support multiply, and blending it as mix gives clearly wrong colors, so stop. (We only
                // get here with Only Geometry off; with it on, colors aren't read and the shape imports fine.)
                const char* blendC = descendant->Attribute("blendmethods");
                if (blendC) {
                    std::istringstream blends(blendC);
                    std::string blend;
                    while (blends >> blend) {
                        if (blend == "multiply") {
                            const char* groupC = descendant->Attribute("id");
                            std::string message = std::string("Error: Multiproperties group ")
                                + (groupC ? groupC : "(no id)") + " uses the multiply blend method, which Read3mf "
                                "does not yet support. Turn on Only Geometry to import the shape without colors.";
                            std::cerr << message << std::endl;
                            this->addError(SOP_MESSAGE, message.c_str());
                            return ErrorCode::OTHER;
                        }
                    }
                }
                // When the first layer is a base material, the 3mf spec recommends blending the layers above it
                // on their own (starting from layer 2's own alpha) and laying the result over the material. We
                // blend bottom-up, which gives the same colors only where layer 2 is fully opaque. (Base materials
                // come before the multiproperties that use them, so basematDict already knows this one.)
                const char* pidsC = descendant->Attribute("pids");
                if (pidsC) {
                    std::istringstream pidList(pidsC);
                    int firstPid = -1;
                    int secondPid = -1;
                    if ((pidList >> firstPid) && (pidList >> secondPid)
                        && this->basematDict.find(firstPid) != this->basematDict.end()
                        && this->secondLayerIsPartlyTransparent(descendant, secondPid)) {
                        const char* groupC = descendant->Attribute("id");
                        this->addReadWarning(std::string("Multiproperties group ") + (groupC ? groupC : "(no id)")
                            + " has a base material as its first layer and a partly transparent second layer. Read3mf "
                            "blends the layers in order, not as the 3mf spec recommends for this case, so some colors "
                            "may differ from what the file intends.");
                    }
                }
                err = handleMultiproperties(descendant);
            } else if (tag_name == "m:compositematerials") {
                int compositeId = -1;
                if (descendant->QueryIntAttribute("id", &compositeId) == tinyxml2::XML_SUCCESS) {
                    this->compositeIds.insert(compositeId); // So an error about a multiproperties layer can name it
                }
                std::cerr << "Warning: We do not yet handle composite materials, so results might be suspect." << std::endl;
            } else {
                // Use std::string for warning message formatting
                std::cerr << "[Warning: We do not yet handle the resource " << tag_name << ", so results might be suspect." << std::endl;
            }
        } // XXXXX I think it's okay if we don't do an else here when we're only doing geometry

        if (err != ErrorCode::SUCCESS) {
            return err;
        }
        descendant = descendant->NextSiblingElement();
    }

    LOG_DEBUG(this->debug, "Exiting handleResourcesForSubnet");

    return ErrorCode::SUCCESS;
}


//
// Parse the resources part of the tree and set up Houdini data structures.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleResources(XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleResources");
    ErrorCode err = ErrorCode::SUCCESS;

    // Get the first child element of 'element'
    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        const char* local = localName(tag_name_cstr);
        if (tag_name == "object") {
            err = handleObject(descendant);        
        } else if (strcmp(local, "image3d") == 0) {
            err = handleImage3D(descendant);
        } else if (strcmp(local, "functionfromimage3d") == 0) {
            err = handleFunctionFromImage3D(descendant);
        } else if (strcmp(local, "volumedata") == 0) {
            err = handleVolumeData(descendant);
        } else if (strcmp(local, "basematerials") == 0) {
            handleBasematerialNames(descendant); // for volumetric composites, which refer to them
        } else if (strcmp(local, "implicitfunction") == 0 || strcmp(local, "function") == 0) {
            this->addReadWarning("This file has implicit functions (3mf Implicit Extension), which Read3mf does "
                "not currently read. Level sets that use them are left out.");
        }
        if (err != ErrorCode::SUCCESS) {
            return err;
        }
        descendant = descendant->NextSiblingElement();
    }

    LOG_DEBUG(this->debug, "Exiting handleResources");

    return ErrorCode::SUCCESS;
}


//
// Parse the entry that sets up a colorgroup.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleColorgroup(XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleColorgroup");

    std::vector<PixelColor> colorArray;
    int id;
    
    tinyxml2::XMLError result = element->QueryIntAttribute("id", &id);

    if (result != tinyxml2::XML_SUCCESS) {
        addError(UT_ERROR_FATAL, "Error: Colorgroup element is missing an 'id' or has a non-integer 'id' attribute.");
        std::cerr << "Error: Colorgroup element is missing an 'id' or has a non-integer 'id' attribute." << std::endl;
        return SOP_Read3mf::ErrorCode::BAD_3MF; 
    }
    if (colorDict.count(id)) {
        LOG_DEBUG(this->debug, "Got colorgroup id " << id << " again.");
        addError(UT_ERROR_FATAL, "Error: Repeated colorgroup id found.");
        return SOP_Read3mf::ErrorCode::BAD_3MF;
    }
    
    for (tinyxml2::XMLElement* descendant = element->FirstChildElement(); 
        descendant != nullptr; 
        descendant = descendant->NextSiblingElement()) {
        
        LOG_DEBUG(false, "testing element");

        if (strcmp(descendant->Name(), "m:color") == 0) {
            PixelColor color;
            ErrorCode err = handleColor(descendant, color);
            if (err != ErrorCode::SUCCESS) {
                std::cerr << "Error: Could not get color for colorgroup." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            LOG_DEBUG(false, "Color returned is " << color);
            colorArray.push_back(color);
        }
    }
    for (int i = 0; i < colorArray.size(); i++) {
        LOG_DEBUG(false, "Color Array of " << i << " is " << colorArray[i]);
    }
    
    colorDict[id] = colorArray;

    LOG_DEBUG(this->debug, "Exiting handleColorgroup");

    return ErrorCode::SUCCESS;
}


//
// Parse the entry that sets up base materials.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleBasematerials(XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleBasematerial");

    std::vector<PixelColor> colorArray;
    int id;
    
    tinyxml2::XMLError result = element->QueryIntAttribute("id", &id);

    if (result != tinyxml2::XML_SUCCESS) {
        addError(UT_ERROR_FATAL, "Error: basematerial element is missing an 'id' or has a non-integer 'id' attribute.");
        std::cerr << "Error: basematerial element is missing an 'id' or has a non-integer 'id' attribute." << std::endl;
        return SOP_Read3mf::ErrorCode::BAD_3MF; 
    }
    if (basematDict.count(id)) {
        LOG_DEBUG(this->debug, "Got basematerial id " << id << " again.");
        addError(UT_ERROR_FATAL, "Error: Repeated basematerial id found.");
        return SOP_Read3mf::ErrorCode::BAD_3MF;
    }
    
    for (tinyxml2::XMLElement* descendant = element->FirstChildElement(); 
        descendant != nullptr; 
        descendant = descendant->NextSiblingElement()) {
        
        LOG_DEBUG(false, "testing element");

        if (strcmp(descendant->Name(), "base") == 0) {
            PixelColor color;
            ErrorCode err = handleBase(descendant, color);
            if (err != ErrorCode::SUCCESS) {
                std::cerr << "Error: Could not get base material color for base materials." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            LOG_DEBUG(false, "Base color returned is " << color);
            colorArray.push_back(color);
        }
    }
    for (int i = 0; i < colorArray.size(); i++) {
        LOG_DEBUG(false, "Base color Array of " << i << " is " << colorArray[i]);
    }
    
    basematDict[id] = colorArray;

    LOG_DEBUG(this->debug, "Exiting handleBasematerials");

    return ErrorCode::SUCCESS;
}


//
// Parse the color and return it.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleColor(XMLElement* element, PixelColor& color) {

    LOG_DEBUG(false, "Entering handleColor");

    const char* color_attr = element->Attribute("color");

    if (!color_attr) {
        LOG_DEBUG(this->debug, "Error: A color has no information.");
        return SOP_Read3mf::ErrorCode::BAD_3MF; 
    }

    // If the attribute exists, copy the C-string value into the std::string reference.
    color = convertHexStringToPixelColor(color_attr);

    LOG_DEBUG(false, "Exiting handleColor");

    return ErrorCode::SUCCESS;
}


//
// Parse the basematerial color and return it.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleBase(XMLElement* element, PixelColor& color) {

    LOG_DEBUG(false, "Entering handleBase");

    const char* color_attr = element->Attribute("displaycolor");

    if (!color_attr) {
        LOG_DEBUG(this->debug, "Error: A base color (displaycolor) has no information.");
        return SOP_Read3mf::ErrorCode::BAD_3MF; 
    }

    // If the attribute exists, copy the C-string value into the std::string reference.
    color = convertHexStringToPixelColor(color_attr);

    LOG_DEBUG(false, "Exiting handleBase");

    return ErrorCode::SUCCESS;
}


//
// Locate and set up the required texture. Create matnet nodes
// and material nodes as needed.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleTexture2d(tinyxml2::XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleTexture2d.");

    int id;
    tinyxml2::XMLError result = element->QueryIntAttribute("id", &id);
    if (result != tinyxml2::XML_SUCCESS) {
        addError(UT_ERROR_FATAL, "Error: Texture2d element is missing an 'id' or has a non-integer 'id' attribute.");
        std::cerr << "Error: Texture2d element is missing an 'id' or has a non-integer 'id' attribute." << std::endl;
        return SOP_Read3mf::ErrorCode::BAD_3MF; 
    }

    const char* contenttypeC; 
    std::string contenttype;
    result = element->QueryStringAttribute("contenttype", &contenttypeC);
    if (result != tinyxml2::XML_SUCCESS) {
        addError(UT_ERROR_FATAL, "Error: A texture failed to have a contenttype.");
        std::cerr << "Error: A texture failed to have a contenttype." << std::endl;
        return SOP_Read3mf::ErrorCode::BAD_3MF; 
    } else {
        contenttype = contenttypeC;
    }

    const char* pathC;
    std::string path;
    result = element->QueryStringAttribute("path", &pathC);
    if (result != tinyxml2::XML_SUCCESS) {
        addError(UT_ERROR_FATAL, "Error: A file-based texture failed to have a path.");
        std::cerr << "Error: A file-based texture failed to have a path." << std::endl;
        return SOP_Read3mf::ErrorCode::BAD_3MF; 
    } else {
        path = pathC;
        LOG_DEBUG(this->debug, "Texture path is " << path);
    }

    const char* filterC;
    Filters filter = Filters::AUTO; //default
    result = element->QueryStringAttribute("filter", &filterC);
    if (result == tinyxml2::XML_SUCCESS) {
        // Not fatal: we carry on with the default filter.
        this->addReadWarning("This file sets a filter on a texture, which we do not yet handle. "
            "The default filter is used instead.");
    }

    Tiling tilestyleu = Tiling::WRAP;  // set defaults
    Tiling tilestylev = Tiling::WRAP;

    const char* tileUC;
    result = element->QueryStringAttribute("tilestyleu", &tileUC);
    if (result != tinyxml2::XML_SUCCESS) {
        LOG_DEBUG(false, "Warning: No tiling information in the u direction -- will set to default 'wrap'.");
    } else {
        LOG_DEBUG(this->debug, "We have " << tileUC << " style texture tiling in U.");
        if (std::strcmp(tileUC, "wrap") == 0) {
           ; // Already set as default 
        } else if (std::strcmp(tileUC, "mirror") == 0) {
            tilestyleu = Tiling::MIRROR;
        } else if (std::strcmp(tileUC, "none") == 0) {
            tilestyleu = Tiling::NONE;
        } else if (std::strcmp(tileUC,"clamp") == 0) {
            tilestyleu = Tiling::CLAMP;
        } else {
            // Note: For addError, we can't easily use << unless your macro supports it, 
            // so I'm using a temporary stringstream here to keep the code clean.
            std::stringstream ss;
            ss << "Type of requested tiling (" << tileUC << ") in u is unknown. Will default to wrap.";
            this->addReadWarning(ss.str());
        }
    }

    const char* tileVC;
    result = element->QueryStringAttribute("tilestylev", &tileVC);
    if (result != tinyxml2::XML_SUCCESS) {
        LOG_DEBUG(false, "Warning: No tiling information in the v direction -- will set to default 'wrap'.");
    } else {
        LOG_DEBUG(this->debug, "We have " << tileVC << " style texture tiling in V.");
        if (std::strcmp(tileVC, "wrap") == 0) {
           ; // Already set as default 
        } else if (std::strcmp(tileVC, "mirror") == 0) {
            tilestylev = Tiling::MIRROR;
        } else if (std::strcmp(tileVC, "none") == 0) {
            tilestylev = Tiling::NONE;
        } else if (std::strcmp(tileVC, "clamp") == 0){
            tilestylev = Tiling::CLAMP;
        } else {
            std::stringstream ss;
            ss << "Type of requested tiling (" << tileVC << ") in v is unknown. Will default to wrap.";
            this->addReadWarning(ss.str());
        }
    }

    path = this->extractFolder + path;

    // Give grayscale textures RGB or RGBA copies, which every renderer reads the same way. Everything after
    // this (tiling copies, shaders, sampling for Cd) uses the copy.
    std::string expandedPath;
    if (!expandGrayTexture(path, expandedPath, this->debug)) {
        std::string message = "Error: Couldn't convert grayscale texture " + path + " to color. The file may be "
            "open in another program, such as a render view showing an earlier read. Close it and press Read again.";
        std::cerr << message << std::endl;
        this->addError(SOP_MESSAGE, message.c_str());
        return ErrorCode::OTHER;
    }
    path = expandedPath;

    // Deal with tiling.
    std::string usePath;
    if (handleTiling(id, path, tilestyleu, tilestylev, usePath) != ErrorCode::SUCCESS) {
        std::cerr << "Error: Unable to handle tiling of texture " << usePath << std::endl;
        return ErrorCode::OTHER;
    }
    textureFilesDict[id] = usePath;
    if (!this->overrideShader) {
        // Set up shader and opaque shader nodes
        if (handleShaders() != ErrorCode::SUCCESS) {
            LOG_DEBUG(this->debug, "Unable to gather shader information.");
            return ErrorCode::OTHER;
        }
    }

    LOG_DEBUG(this->debug, "Exiting handleTexture2d.");

    return ErrorCode::SUCCESS;
}


//
// Modify texture image depending on the type of tiling required.
// Set up how we'll need to modify uv's as we read them in later. Alas, here we
// don't yet know the max uv coordinates, so if the tile style is clamp or none,
// we might have to re-edit the texture we put together here.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleTiling(int id, std::string path, Tiling tilestyleU, Tiling tilestyleV, std::string& usePath) {

    LOG_DEBUG(this->debug, "Entering handleTiling");
    LOG_DEBUG(false, "We came in with path of " << path);

    std::string dir;
    std::string stem;
    std::string suffix;
    usePath = path;
    
    getFileInfo(usePath, dir, stem, suffix);
    
    int width, height, numChannels;
    // Load image from file
    // Return value is a pointer to the start of the pixel data
    unsigned char* originalData = stbi_load(
        usePath.c_str(),// file path
        &width,         // address for storing width
        &height,        // address for storing height
        &numChannels,  // address for string number of channels (3 for RGB, 4 for RGBA)
        0               // desired # of channels (0 means the file's channels, 4 means force RGBA)
    );

    if (!originalData) {
        std::cerr << "Error: Unable to open texture file " << path << std::endl;
        return ErrorCode::FILE_FAILURE;
    }

    // Default values for scale to start with
    textureModifyUVsDict.emplace(id, TextureInfo(1.0, 1.0, tilestyleU, tilestyleV));

    // XXX
    // I'm setting clamp tiling to none here. They are mostly the same except for none doing something
    // different about alpha=0 except on the first layer. So I treat them the same way in the rest of
    // the code. I'll have to come back and differentiate between them.
    //
    bool success = true; // Default tiling is wrap, which should pass through this function with success
    if (tilestyleU == Tiling::CLAMP) {
        tilestyleU = Tiling::NONE;
    } else if (tilestyleV == Tiling::CLAMP) {
        tilestyleV = Tiling::NONE;
    }
    // For Wrap/Wrap we do nothing.
    if (tilestyleU == Tiling::MIRROR && tilestyleV == Tiling::MIRROR) {
        success = textureMirrorMirror(originalData, width, height, numChannels, dir, stem, suffix, usePath, this->debug);
        textureModifyUVsDict[id] = {0.5f, 0.5f, tilestyleU, tilestyleV};
    } else if (tilestyleU == Tiling::MIRROR && tilestyleV == Tiling::WRAP) {
        success = textureMirrorWrap(originalData, width, height, numChannels, dir, stem, suffix, usePath, this->debug);
        textureModifyUVsDict[id] = {0.5f, 1.0f, tilestyleU, tilestyleV};
    } else if (tilestyleU == Tiling::WRAP && tilestyleV == Tiling::MIRROR) {
        success = textureWrapMirror(originalData, width, height, numChannels, dir, stem, suffix, usePath, this->debug);
        textureModifyUVsDict[id] = {1.0f, 0.5f, tilestyleU, tilestyleV};
    } else if (tilestyleU == Tiling::MIRROR && tilestyleV == Tiling::NONE) {
        // Just a simple mirror in U and we wait to do the streaking for NONE until later
        success = textureMirrorWrap(originalData, width, height, numChannels, dir, stem, suffix, usePath, this->debug);
        textureModifyUVsDict[id] = {0.5f, 1.0f, tilestyleU, tilestyleV};
    } else if (tilestyleU == Tiling::NONE && tilestyleV == Tiling::MIRROR) {
        // Just a simple mirror in V and we wait to do the streaking for NONE until later
        success = textureWrapMirror(originalData, width, height, numChannels, dir, stem, suffix, usePath, this->debug);
        textureModifyUVsDict[id] = {1.0f, 0.5f, tilestyleU, tilestyleV};
    }
    // Note that we do not deal with clamp/none tiling here, since we need to know the max and min uv coordinates
    // before we can do that. That happens in handleTexture2dgroup() instead.
    LOG_DEBUG(false, "Coming back from tiling, usePath is now " << usePath);

    stbi_image_free(originalData);
    LOG_DEBUG(this->debug, "Exiting handleTiling with success of " << success);
    if (!success) {
        return ErrorCode::OTHER;
    }
    return ErrorCode::SUCCESS;
}


//
// Parse the texture2dgroup and set up uv info for the texture.
// Since we don't know the max uv coordinates until this point, we might have to
// create a new texture if the tiling style is clamp or none. This is a total pain, but
// I'm not sure what else to do, since when we handle the tiling originally, we don't know
// the max coordinates, so there's no point in creating the new texture there.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleTexture2dgroup(tinyxml2::XMLElement* element) {                

    LOG_DEBUG(this->debug, "Entering handleTexture2dgroup.");

    const char* id_cstr = element->Attribute("id");
    if (id_cstr == nullptr) {
        std::cerr << "Error: A texture2dgroup has no id." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    const int id = std::stoi(id_cstr);
    const char* texid_cstr = element->Attribute("texid");
    if (texid_cstr == nullptr) {
        std::cerr << "Error: A texture2dgroup has no texid." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    const int texid = std::stoi(texid_cstr);

    // Get the texture file for this texid
    auto itf = textureFilesDict.find(texid);
    if (itf == textureFilesDict.end()) {
        std::cerr << "Error: 3mf file uses a texid that hasn't defined." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    std::string textureFile = itf->second;
    LOG_DEBUG(false, "Got textureFile from dict of " << textureFile);
    LOG_DEBUG(false, "Got texid " << texid << " and id " << id);

    // Get the info about tiling for this texture
    auto ituv = textureModifyUVsDict.find(texid);
    if (ituv == textureModifyUVsDict.end()) {
        std::cerr << "Error: We failed to have tiling information for a texid." << std::endl;
        return ErrorCode::OTHER;
    }
    TextureInfo choice = ituv->second;
    std::array<float, 2> scaling = choice.scaling;
    Tiling tilestyleU = choice.tileU;
    Tiling tilestyleV = choice.tileV;
    LOG_DEBUG(false, "We have scaling of " << scaling[0] << ", " << scaling[1]);

    //texturePid2IdDict[id] = texid; // id here is pid on triangles
    //LOG_DEBUG(this->debug, "Set texturePid2IdDict of id " << id << " to texid " << texid);

    // In case we need to transform coordinates after a clampTexture()
    using FP_Type = float;
    FP_Type maxU = -std::numeric_limits<FP_Type>::infinity();
    FP_Type maxV = -std::numeric_limits<FP_Type>::infinity();
    FP_Type minU = std::numeric_limits<FP_Type>::infinity();
    FP_Type minV = std::numeric_limits<FP_Type>::infinity();
    float u;
    float v;

    int coordCount = 0;
    for (auto* child = element->FirstChildElement("m:tex2coord"); child; child = child->NextSiblingElement("m:tex2coord")) {
        coordCount++;
        if (getTexCoord(child, u, v) != ErrorCode::SUCCESS) {
            std::cerr << "Error: Unable to get uv coordinate information." << std::endl;
            return ErrorCode::BAD_3MF;
        }
        maxU = std::max(maxU, u);
        minU = std::min(minU, u);
        maxV = std::max(maxV, v);
        minV = std::min(minV, v);
    }

    LOG_DEBUG(false, "maxU " << maxU << " maxV " << maxV << " minU " << minU << " minV " << minV);

    std::vector<UT_Vector2> arrayOfCoords;
    arrayOfCoords.reserve(coordCount); // Do this all at once to avoid repeated allocations & memory fragmenting
    LOG_DEBUG(false, "Reserved " << coordCount << " items of memory in arrayOfCoords");
    texture2dgroupDict[id].texturePath = textureFile; // The original file -- but it might get overwritten by clamping
    // texture2dgroupDict[id].texturePath.harden(); // Changed this to UT_StringHolder so no need to harden
    LOG_DEBUG(false, "set texture2dgroupDict of id " << id << " to " << textureFile);
    texture2dgroupDict[id].originalTexId = texid;

    // Offset and scale for this group's coordinates on a clamp or none axis, worked out by clampTexture().
    // They belong to this group alone: another group using the same texture can reach a different range.
    std::array<float, 2> clampScale = {1.0f, 1.0f};
    std::array<float, 2> clampOffset = {0.0f, 0.0f};
    bool clampU = (tilestyleU == Tiling::NONE || tilestyleU == Tiling::CLAMP);
    bool clampV = (tilestyleV == Tiling::NONE || tilestyleV == Tiling::CLAMP);

    if (clampU || clampV) {
        // With a clamp or none texture we have to make a new texture file with clamping.
        std::string noneFile;
        if (clampTexture(texid, id, textureFile, clampU, clampV, maxU, maxV, minU, minV, textureFile,
            clampScale, clampOffset, tilestyleU == Tiling::NONE, tilestyleV == Tiling::NONE, noneFile)
            != ErrorCode::SUCCESS) {
            std::cerr << "Error: Unable to redo uv coordinate range information." << std::endl;
            return ErrorCode::OTHER;
        }
        texture2dgroupDict[id].texturePath = textureFile; // overwrite with name of new texture file from clamping
        texture2dgroupDict[id].noneTexturePath = noneFile; // empty unless tilestyle "none" needed one
        //texture2dgroupDict[id].texturePath.harden(); // Changed to UT_StringHolder so no need to harden
        LOG_DEBUG(false, "Returned from clamp and set texture2dgroupDict of  id " << id << " to " << textureFile);
    }

    // The texture's own scaling (from mirroring, say) applies to wrap and mirror axes. A clamp or none axis
    // uses this group's offset and scale from clampTexture() instead.
    std::array<float, 2> offset = {0.0f, 0.0f};
    if (clampU) {
        scaling[0] = clampScale[0];
        offset[0] = clampOffset[0];
    }
    if (clampV) {
        scaling[1] = clampScale[1];
        offset[1] = clampOffset[1];
    }
    LOG_DEBUG(false, "Coordinate transform: scale " << scaling[0] << ", " << scaling[1] << " offset " << offset[0]
        << ", " << offset[1] << " for group " << id);

    // iterate through all siblings of the first child
    //while (child) {
    for (auto* child = element->FirstChildElement("m:tex2coord"); child; child = child->NextSiblingElement("m:tex2coord")) {
        const char* full_tag = child->Name();
        if (std::strcmp(full_tag, "m:tex2coord") == 0) {
            float u;
            float v;
            if (getTexCoord(child, u, v) != ErrorCode::SUCCESS) {
                    std::cerr << "Error: Unable to get uv coordinate information." << std::endl;
                    return ErrorCode::BAD_3MF;
            }
            LOG_DEBUG(false, "we're going to modify using scale " << scaling[0] << " " << scaling[1]);
            LOG_DEBUG(false, "starting with u " << u << " and v " << v);
            // Modify uvs based on transform info
            u = (u - offset[0]) * scaling[0];
            v = (v - offset[1]) * scaling[1];
            LOG_DEBUG(false, "and now we have u " << u << " and v " << v);

            arrayOfCoords.push_back({u, v});
            LOG_DEBUG(false, "Did push");
        }
    }

    // Assign the result to the class member
    this->texture2dgroupDict[id].coords = std::move(arrayOfCoords);

    LOG_DEBUG(this->debug, "Exiting handleTexture2dgroup.");
    return ErrorCode::SUCCESS;
}


//
// Create the texture image for a tiling style (clamp or none)
// that requires it, now that we know the max and min coordinates.
// Also modify the transform that we'll use to modify uv's as we read them in later.
// 
// Returns true for success;
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::clampTexture(const int texid, const int groupId, std::string texturePathFs, bool redoU, bool redoV, float maxU, float maxV,
    float minU, float minV, std::string& usePath, std::array<float, 2>& scaleOut, std::array<float, 2>& offsetOut,
    bool noneU, bool noneV, std::string& noneUsePath) {                

    LOG_DEBUG(this->debug, "Entering clampTexture.");
    LOG_DEBUG(false, "Came in with maxU " << maxU << " maxV " << maxV);
    LOG_DEBUG(false, "Came in with minU " << minU << " minV " << minV);

    std::string dir;
    std::string stem;
    std::string suffix;
    getFileInfo(texturePathFs, dir, stem, suffix);

    int width;
    int height;
    int numChannels;

    // load texture as it is currently
    unsigned char* originalData = stbi_load(texturePathFs.c_str(), &width, &height, &numChannels, 0);
    LOG_DEBUG(false, "From original data we have width " << width << " and height " << height << " numChannels "
        << numChannels);

    if (!originalData) {
        std::cerr << "Error: Failed to open required texture " << texturePathFs << std::endl;
        // Figure out how to return a Houdini error XXX
        return ErrorCode::OTHER;
    }
    // After this point, we can't return arbitrarily, since we have to free the data buffer.
    // We do that at the end of the function.

    int pixelBytes = numChannels;
    int originalRowStride = width * pixelBytes;

    // How much streaking do we need to do on the sides? (A clamp or none axis is never also mirrored, so its
    // coordinates are used as they are.)
    int extendRight = 0;
    int extendLeft = 0;
    int extendUp = 0;
    int extendDown = 0;

    if (maxU > 1 && redoU) {
        extendRight = ceil(width * (maxU - 1.0));
    }
    if (minU < 0 && redoU) {
        extendLeft = ceil(width * (0.0 - minU));
    }
    if (maxV > 1 && redoV) {
        extendUp = ceil(height * (maxV - 1.0)); // Because V is flipped
    }
    if (minV < 0 && redoV) {
        extendDown = ceil(height * (0.0 - minV)); // Because V is flipped
    }
    LOG_DEBUG(false, "We have maxU " << maxU << " minU " << minU << " maxV " << maxV << " minV " << minV);
    LOG_DEBUG(false, "We have extendLeft " << extendLeft << " extendRight " << extendRight << " extendDown "
        << extendDown << " extendUp " <<  extendUp);

    // The copy covers original coordinates from lo to hi on each clamped axis: the image's own 0 to 1 plus the
    // streaks, measured in whole pixels (the streak widths were rounded up). So a coordinate u lands at
    // (u - lo) / (hi - lo) on the copy. Hand that back as an offset (lo) and a scale (1 / (hi - lo)); on an axis
    // with no streaks that's offset 0 and scale 1, i.e. the coordinates are used unchanged.
    scaleOut = {1.0f, 1.0f};
    offsetOut = {0.0f, 0.0f};
    if (redoU) {
        float lo = -static_cast<float>(extendLeft) / width;
        float hi = 1.0f + static_cast<float>(extendRight) / width;
        scaleOut[0] = 1.0f / (hi - lo);
        offsetOut[0] = lo;
    }
    if (redoV) {
        float lo = -static_cast<float>(extendDown) / height;
        float hi = 1.0f + static_cast<float>(extendUp) / height;
        scaleOut[1] = 1.0f / (hi - lo);
        offsetOut[1] = lo;
    }
    LOG_DEBUG(false, "Clamp transform: scale " << scaleOut[0] << ", " << scaleOut[1] << " offset " << offsetOut[0]
        << ", " << offsetOut[1]);

    // If no coordinate reaches outside the image, the clamped copy would be identical to the original, so
    // use the original and don't write anything.
    if (extendLeft == 0 && extendRight == 0 && extendUp == 0 && extendDown == 0) {
        usePath = texturePathFs;
        stbi_image_free(originalData);
        LOG_DEBUG(this->debug, "No clamped copy needed for " << texturePathFs << "; exiting clampTexture.");
        return ErrorCode::SUCCESS;
    }

    // For tilestyle "none", also write a copy whose streaks on the "none" axes are fully transparent, for use
    // where the group is a multiproperties layer above the first. (The streaked copy above is still right for
    // every other use, where "none" behaves as "clamp".) Always RGBA png, so it can hold the alpha.
    noneUsePath.clear();
    bool noneStreaks = (noneU && (extendLeft > 0 || extendRight > 0)) || (noneV && (extendUp > 0 || extendDown > 0));
    auto writeNoneCopy = [&](const unsigned char* image, int finalWidth, int finalHeight) -> bool {
        std::vector<unsigned char> rgba((size_t)finalWidth * finalHeight * 4);
        for (int y = 0; y < finalHeight; ++y) {
            bool streakV = (y < extendUp || y >= extendUp + height);
            for (int x = 0; x < finalWidth; ++x) {
                bool streakU = (x < extendLeft || x >= extendLeft + width);
                const unsigned char* src = image + ((size_t)y * finalWidth + x) * numChannels;
                unsigned char* dst = rgba.data() + ((size_t)y * finalWidth + x) * 4;
                if (numChannels >= 3) {
                    dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
                } else {
                    dst[0] = dst[1] = dst[2] = src[0];
                }
                dst[3] = (numChannels == 4) ? src[3] : (numChannels == 2 ? src[1] : 255);
                if ((noneU && streakU) || (noneV && streakV)) {
                    dst[3] = 0;
                }
            }
        }
        std::string nonePath = dir + "/" + stem + "-none" + std::to_string(groupId) + ".png";
        if (!stbi_write_png(nonePath.c_str(), finalWidth, finalHeight, 4, rgba.data(), finalWidth * 4)) {
            std::cerr << "Error: couldn't write a new version of texture " << stem << suffix << " to: " << nonePath
                << std::endl;
            return false;
        }
        noneUsePath = nonePath;
        return true;
    };

    int success;

    // If clamping in both directions, we iterate through all "finalHeight" rows of the new image, and for each row,
    // we determine what data to place in the extended width of the new row.
    if (redoU && redoV) {
        int finalWidth = width + extendLeft + extendRight;
        int finalHeight = height + extendUp + extendDown;
        int finalRowStride = finalWidth * pixelBytes;
        
        std::vector<unsigned char> newData(finalWidth * finalHeight * numChannels);
        unsigned char* newImagePtr = newData.data();

        LOG_DEBUG(false, "We have finalWidth " << finalWidth << " and finalHeight " << finalHeight
            << " and finalRowStride " << finalRowStride << " and numChannels " << numChannels);
        // Pixel data for the left-most or right-most single column pixel
        //unsigned char edgePixelData[pixelBytes];
        std::vector<unsigned char> edgePixelData(pixelBytes);
        
        // Edge rows from the original image for V-clamping
        const unsigned char* originalTopRow = originalData; // y=0
        const unsigned char* originalBottomRow = originalData + (height - 1) * originalRowStride; // y=height-1

        // Row by row, piece together what we need
        for (int y = 0; y < finalHeight; ++y) {
            unsigned char* newRow = newImagePtr + (y * finalRowStride);
            const unsigned char* sourceRow = nullptr;

            // Determine the source row for v-clamping
            if (y < extendUp) {
                // v-clamping: use the original top row
                sourceRow = originalTopRow;
            } else if (y >= (extendUp + height)) {
                // v-clamping: use the original bottom row
                sourceRow = originalBottomRow;
            } else {
                // The row is from the original image.
                // We adjust y by -extendUp to get the index into the original data
                int originalY = y - extendUp; 
                sourceRow = originalData + (originalY * originalRowStride);
            }

            // Now handle the U direction: left streak, original content, right streak.

            // For a left streak, use the first pixel of the sourceRow
            const unsigned char* leftEdgePixelPtr = sourceRow;
            //std::memcpy(edgePixelData, leftEdgePixelPtr, pixelBytes); // Can't do this on Windows, must do the next line instead
            std::memcpy(edgePixelData.data(), leftEdgePixelPtr, pixelBytes);
            for (int x = 0; x < extendLeft; ++x) {
                std::memcpy(newRow + x * pixelBytes, edgePixelData.data(), pixelBytes);
            }

            // Now the original content (or the V-streaked row)
            // Copy the full width of the sourceRow (which is originalRowStride long)
            std::memcpy(newRow + extendLeft * pixelBytes, sourceRow, originalRowStride);

            // For a right streak, use the last pixel of the sourceRow
            const unsigned char* rightEdgePixelPtr = sourceRow + (width - 1) * pixelBytes;
            std::memcpy(edgePixelData.data(), rightEdgePixelPtr, pixelBytes);
            // The destination starts after the left streak and the copied original/streaked row data
            unsigned char* destPtr = newRow + (extendLeft * pixelBytes) + originalRowStride; 
            for (int x = 0; x < extendRight; ++x) {
                std::memcpy(destPtr + x * pixelBytes, edgePixelData.data(), pixelBytes);
            }
        }

        success = writeNewTexture(dir, stem, suffix, "-clampedUV" + std::to_string(groupId), finalWidth, finalHeight, numChannels,
            newImagePtr, finalRowStride, usePath, this->debug);
        if (success && noneStreaks) {
            success = writeNoneCopy(newImagePtr, finalWidth, finalHeight);
        }

    // For clamping in the U direction, we only have to worry about streaking in the left or right directions.
    } else if (redoU) {
        int finalWidth = width + extendLeft + extendRight;
        int finalHeight = height;
        int finalRowStride = finalWidth * pixelBytes;
        LOG_DEBUG(false, "We have width " << width << " and finalWidth " << finalWidth);

        std::vector<unsigned char> newData(finalWidth * finalHeight * numChannels);
        unsigned char* newImagePtr = newData.data();

        // Pixel data for the left-most or right-most column that will be streaked
        //unsigned char edgePixelData[pixelBytes];
        std::vector<unsigned char> edgePixelData(pixelBytes);

        // Copy edge pixels on left, then original image, then edge pixels on right
        // Do this row by row
        for (int y = 0; y < height; ++y) {
            unsigned char* newRow = newImagePtr + (y * finalRowStride);
            const unsigned char* originalRow = originalData + (y * originalRowStride);

            // The first pixel of the original image is what we streak on the left side of the new image
            unsigned char* edgePixelPtr = const_cast<unsigned char*>(originalRow);
            std::memcpy(edgePixelData.data(), edgePixelPtr, pixelBytes);
            // Now streak it on the left
            for (int x = 0; x < extendLeft; ++x) {
                if (y < 10 && x < 10) {
                    LOG_DEBUG(false, "We're streaking left by " << pixelBytes);
                }
                std::memcpy(newRow + x * pixelBytes, edgePixelData.data(), pixelBytes);
            }

            // Now copy the original image row
            if (y < 10) {
                LOG_DEBUG(false, "We're copying original row to " << extendLeft * pixelBytes);
                LOG_DEBUG(false, "It is " << originalRowStride << " long.");
            }
            std::memcpy(newRow + extendLeft * pixelBytes, originalRow, originalRowStride);

            // The last pixel of the original row is at (width - 1)
            edgePixelPtr = const_cast<unsigned char *>(originalRow) + (width - 1) * pixelBytes;
            // Streak on the right -- it's the last pixel of the original image that gets streaked
            std::memcpy(edgePixelData.data(), edgePixelPtr, pixelBytes);
            for (int x = 0; x < extendRight; ++x) {
                if (y < 10 && x < 10) {
                    LOG_DEBUG(false, "We're streaking right at " << (extendLeft * pixelBytes) + originalRowStride + x * pixelBytes
                        << " by " << pixelBytes);
                }
                std::memcpy(newRow + (extendLeft * pixelBytes) + originalRowStride + x * pixelBytes, edgePixelData.data(), pixelBytes);
            }
        }
        
        success = writeNewTexture(dir, stem, suffix, "-clampedU" + std::to_string(groupId), finalWidth, finalHeight, numChannels,
            newImagePtr, finalRowStride, usePath, this->debug);
        if (success && noneStreaks) {
            success = writeNoneCopy(newImagePtr, finalWidth, finalHeight);
        }

    // For clamping in the V direction, we only have to worry about streaking in the up or down directions.
    // This is easier than in U, since while we're in a streak section, the whole row is a streak and not
    // a pixel-by-pixel placement of data.
    } else if (redoV) { // handle none/clamp in V
        int finalHeight = height + extendUp + extendDown;
        int finalWidth = width;
        int finalRowStride = finalWidth * pixelBytes;
        LOG_DEBUG(false, "We have height " << height << " and finalHeight " << finalHeight);

        std::vector<unsigned char> newData(finalWidth * finalHeight * numChannels);
        unsigned char* newImagePtr = newData.data();

        // Pixel data for the upper-most or lower-most row that will be streaked (a whole row, not one pixel)
        std::vector<unsigned char> edgePixelData(originalRowStride);

        // Start with upper most
        std::memcpy(edgePixelData.data(), originalData, originalRowStride);
        // Copy it to the lower streak
        for (int y = 0; y < extendUp; ++y) {
            std::memcpy(newImagePtr + y * originalRowStride, edgePixelData.data(), originalRowStride);
        }

        // Copy the full original image (width x height) to the next part of the new buffer.
        std::memcpy(newImagePtr + extendUp * originalRowStride, originalData, width * height * numChannels);
        
        // Now get pixel data for the bottom streak and copy it, one row at a time below the original image
        std::memcpy(edgePixelData.data(), originalData + (height - 1) * originalRowStride, originalRowStride);
        for (int y = 0; y < extendDown; ++y) {
            std::memcpy(newImagePtr + (extendUp + height + y) * originalRowStride,
                edgePixelData.data(), originalRowStride);
        }

        success = writeNewTexture(dir, stem, suffix, "-clampedV" + std::to_string(groupId), finalWidth, finalHeight, numChannels,
            newImagePtr, finalRowStride, usePath, this->debug);
        if (success && noneStreaks) {
            success = writeNoneCopy(newImagePtr, finalWidth, finalHeight);
        }
    }

    // Free the original image memory
    stbi_image_free(originalData);
    // The new buffer doesn't need to be freed since it is a std::vector

    // If the clamped copy couldn't be written, stop: some coordinates reach outside the image, and without
    // the copy those areas would come out wrong. On Windows this is often because another program, such as a
    // render view showing an earlier read, still has the file open.
    LOG_DEBUG(this->debug, "Exiting clampTexture.");
    if (!success) {
        std::string message = "Error: Couldn't write the clamped copy of texture " + stem + suffix
            + " (in " + dir + "). The file may be open in another program, such as a render view showing an "
            "earlier read. Close it and press Read again.";
        std::cerr << message << std::endl;
        this->addError(SOP_MESSAGE, message.c_str());
        return ErrorCode::OTHER;
    }
    return ErrorCode::SUCCESS;
}


//
// Parse the uv coordinate information for the texture at a point
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::getTexCoord(tinyxml2::XMLElement* element, float &u, float &v) {
    
    LOG_DEBUG(false, "Entering getTexCoord");

    const char* u_cstr = element->Attribute("u");
    if (u_cstr == nullptr) {
        std::cerr << "Error: A texture coordinate has no u coordinate." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    const char* v_cstr = element->Attribute("v");
    if (v_cstr == nullptr) {
        std::cerr << "Error: A texture coordinate has no v coordinate." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    try {
        u = std::stof(u_cstr);
        v = std::stof(v_cstr);
    } catch (const std::invalid_argument& e) { // if string can't be converted
        std::cerr << "Error: Invalid u or v coordinate value: " << e.what() << std::endl;
        return ErrorCode::BAD_3MF;
    } catch (const std::out_of_range& e) { // too large or too small
        std::cerr << "Error: A u or v coordinate value was out of range: " << e.what() << std::endl;
        return ErrorCode::BAD_3MF;
    }
    
    LOG_DEBUG(false, "Exiting getTexCoord");
    return ErrorCode::SUCCESS;
}


//
// The layers attribute of objGdp, the detail whose triangles are being read, bound once per detail: a new mesh starts
// a new set of layer<k>_* attributes (layerAttrsFor()).
//
void
SOP_Read3mf::bindLayerAttrs(GU_Detail* objGdp) {
    if (this->layerAttrGdp == objGdp) {
        return;
    }
    this->layerAttrs.clear();
    this->previewUV_h.clear();
    this->layers_h.bind(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "layers", 1));
    this->layerAttrGdp = objGdp;
}


//
// Layer k's attributes on the detail bindLayerAttrs() bound, made the first time a triangle needs them: for a color
// layer layer<k>_Cd and layer<k>_alpha, for a texture layer layer<k>_uv and layer<k>_texture. (Layer k can be a color
// in one multiproperties group and a texture in another, so it can have all four.) nullptr if they can't be made.
//
SOP_Read3mf::LayerAttrs*
SOP_Read3mf::layerAttrsFor(int k, MultiType kind) {
    GU_Detail* objGdp = this->layerAttrGdp;
    if (objGdp == nullptr || k < 0) {
        return nullptr;
    }
    if (static_cast<size_t>(k) >= this->layerAttrs.size()) {
        this->layerAttrs.resize(k + 1);
    }
    LayerAttrs& attrs = this->layerAttrs[k];
    const std::string prefix = "layer" + std::to_string(k) + "_";
    if (kind == MultiType::COLOR && !attrs.Cd_h.isValid()) {
        GA_Attribute* color = objGdp->addFloatTuple(GA_ATTRIB_VERTEX, UT_StringHolder(prefix + "Cd"), 3,
                                                    GA_Defaults(1.0));
        if (color == nullptr) {
            return nullptr;
        }
        color->setTypeInfo(GA_TYPE_COLOR);
        attrs.Cd_h.bind(color);
        attrs.alpha_h.bind(objGdp->addFloatTuple(GA_ATTRIB_VERTEX, UT_StringHolder(prefix + "alpha"), 1,
                                                 GA_Defaults(1.0)));
        if (!attrs.Cd_h.isValid() || !attrs.alpha_h.isValid()) {
            return nullptr;
        }
    }
    if (kind == MultiType::TEXTURE && !attrs.uv_h.isValid()) {
        GA_Attribute* uv = objGdp->addFloatTuple(GA_ATTRIB_VERTEX, UT_StringHolder(prefix + "uv"), 2, GA_Defaults(0.0));
        if (uv == nullptr) {
            return nullptr;
        }
        uv->setTypeInfo(GA_TYPE_TEXTURE_COORD);
        attrs.uv_h.bind(uv);
        attrs.texture_h.bind(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, UT_StringHolder(prefix + "texture"), 1));
        if (!attrs.uv_h.isValid() || !attrs.texture_h.isValid()) {
            return nullptr;
        }
    }
    return &attrs;
}


//
// If we're not using a single shader for all our textures, create a shader for each texture plus a
// shader for the opaque version of the texture.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleShaders() {

    LOG_DEBUG(this->debug, "Entering handleShaders");
    
    OP_Node* matnetNode = OPgetDirector()->findNode(this->matnetPath);
    if (!matnetNode) {
        std::cerr << "Error: Cannot find matnet node we already made." << std::endl;
        return ErrorCode::OTHER;
    }
    OP_Network* matnetNet = dynamic_cast<OP_Network*>(matnetNode); // The shaders go in this subnet
    for (const auto& pair : this->textureFilesDict) { // Create a shader for each texture
        int key = pair.first;
        const std::string& value = pair.second;
        OP_Node* shaderNode = matnetNet->createNode("principledshader");
        if (!shaderNode) {
            std::cerr << "Error: Unable to create shader node." << std::endl;
            return ErrorCode::OTHER;
        }
        LOG_DEBUG(this->debug, "Made a shader node");
        UT_String fullShaderPath;
        shaderNode->getFullPath(fullShaderPath);
        LOG_DEBUG(this->debug, "Made shader " << fullShaderPath);
        this->shaderDict[key] = fullShaderPath;
        shaderNode->setFloat("basecolor", 0, 0.0, 1.0f);
        shaderNode->setFloat("basecolor", 1, 0.0, 1.0f);
        shaderNode->setFloat("basecolor", 2, 0.0, 1.0f);
        shaderNode->setInt("basecolor_useTexture", 0, 0, 1);
        //shaderNode->setString(value, CH_STRING_LITERAL, "basecolor_texture", 0, 0.0f);         
        
        OP_Node* opaqueShaderNode = matnetNet->createNode("principledshader");
        if (!opaqueShaderNode) {
            std::cerr << "Error: Unable to create opaque shader node." << std::endl;
            return ErrorCode::OTHER;
        }
        LOG_DEBUG(this->debug, "Made an opaque shader node");
        UT_String fullOpaqueShaderPath;
        opaqueShaderNode->getFullPath(fullOpaqueShaderPath);
        LOG_DEBUG(this->debug, "Made opaque shader " << fullOpaqueShaderPath);
        this->opaqueShaderDict[key] = fullOpaqueShaderPath;
        opaqueShaderNode->setFloat("basecolor", 0, 0.0, 1.0f);
        opaqueShaderNode->setFloat("basecolor", 1, 0.0, 1.0f);
        opaqueShaderNode->setFloat("basecolor", 2, 0.0, 1.0f);
        opaqueShaderNode->setInt("basecolor_useTexture", 0, 0, 1);
        //opaqueShaderNode->setString(value, CH_STRING_LITERAL, "basecolor_texture", 0, 0.0f);
    }
    
      LOG_DEBUG(this->debug, "Exiting handleShaders");
      return ErrorCode::SUCCESS;
}
    

//
// Handle multi-properties. We do this for object-level defaults but also for shaders, mixers, and attributes
// that will be used per layer on triangles.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleMultiproperties(XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleMultiproperties");

    //std::cerr << "Error: We do not yet handle multiproperties." << std::endl;

    const char* id_cstr = element->Attribute("id");
    if (id_cstr == nullptr) {
        std::cerr << "Error: A multiproperties has no id." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    const int id = std::stoi(id_cstr);

    LOG_DEBUG(this->debug, "stop 1");

    // XXXX Should I check if this id has been used for a different multiproperts? Or for some other resource?
    // Should I do that for all the types of them?! Probably.
    const char* pids_cstr = element->Attribute("pids");
    if (pids_cstr == nullptr) {
        std::cerr << "Error: A multiproperties has no list of layer ids." << std::endl;
        return ErrorCode::BAD_3MF;
    }

    LOG_DEBUG(this->debug, "stop 2");

    // Get the list of layer ids
    std::vector<int> layersList;
    while (pids_cstr && *pids_cstr) {
        char* next;
        long val = std::strtol(pids_cstr, &next, 10); // Base 10
        
        // If next == pids_cstr, we didn't find a number
        if (pids_cstr == next) {
            break;
        }
        
        layersList.push_back(static_cast<int>(val));

        pids_cstr = next; // Move the pointer to the start of the next number
    }

    LOG_DEBUG(this->debug, "stop 3");

    if (layersList.size() < 1) {
        std::cerr << "Error: We have multiproperties but the list of them is size 0" << std::endl;
        return ErrorCode::BAD_3MF;
    }

    LOG_DEBUG(this->debug, "stop 4");

    // Cycle through the layers list creating shaders and mixers. For colorgroup ids we'll bind basecolor attributes
    // to the shader later. For texture2dgroup ids we'll set the basecolor to white and use a texture path. We'll
    // bind uv attributes to the shader later. We create mix nodes to mix the accumulated and new shaders together.
    // We feed the alpha value for the mixer between layers later as well.
    // The matnet node we already created is the parent of these shaders. We also create the color and alpha
    // attribute handles and the uv handles for each layer, as needed.
    OP_Node* matnetNode = OPgetDirector()->findNode(this->matnetPath);
    if (!matnetNode) {
        std::cerr << "Error: Cannot find matnet node we already made." << std::endl;
        return ErrorCode::OTHER;
    }
    OP_Network* matnetNet = dynamic_cast<OP_Network*>(matnetNode); // The shaders & mixers go in this subnet
    OP_Node* previousNode; // The accumulated shaders
    bool first = true; // If we're doing the first layer, there are no accumulated shaders
    std::vector<UT_StringHolder> shaderList; // full path to each layer's shader node
    std::vector<MultiType> multiTypes; // The layer type
    int numColorLayers = 0; // The spec only allows one color layer in the stack
    // The spec only allows one material layer in the stack, but it also has to be the 1st layer, so we catch that there
    LOG_DEBUG(this->debug, "There are " << layersList.size() << " layers.");
    //shaderList.reserve(layersList.size());
    OP_Node* lastShaderNode; // This is the one we'll use for the display -- it's the last shader in the stack
    // The stack as attributes (handleTriangle()): a base material first is base_material, not one of the layers, so
    // layer k is layer k + baseLayers of the group. The shaders read those attributes, so a triangle's own values
    // show through its group's network.
    const int baseLayers = (this->basematDict.find(layersList[0]) != this->basematDict.end()) ? 1 : 0;
    std::string layersText;
    std::vector<UT_StringHolder> layerTextures;
    for (size_t i = 0; i < layersList.size(); ++i) { // cycle through the layers
        LOG_DEBUG(this->debug, "Cycle " << i);
        int layer = layersList[i]; // current layer
        auto itc = colorDict.find(layer);
        auto itb = basematDict.find(layer);
        auto itt = texture2dgroupDict.find(layer);
        // Node giving this layer's alpha, if it has one: a color layer's alpha bind, or a texture layer's
        // inline VOP that samples the image's alpha. On a layer after the first, it drives the layermix
        // that puts this layer over the ones beneath (wired up below).
        OP_Node* layerAlphaNode = nullptr;
        
        // Create the shader node
        UT_String shaderName;
        shaderName .sprintf("shader_layer_%d_%d", id, i);
        //OP_Node* shaderNode = ((OP_Network*) matnetNode)->createNode("principledshader", shaderName);
        OP_Node* shaderNode = matnetNet->createNode("principledshader", shaderName);
        if (!shaderNode) {
            std::cerr << "Error: Unable to create shader node." << std::endl;
            return ErrorCode::OTHER;
        }
        LOG_DEBUG(this->debug, "Made a shader node");
        UT_String fullShaderPath;
        shaderNode->getFullPath(fullShaderPath);
        //fullShaderPath.harden(); // This didn't actually take care of the garbage memory problem, now using Holder instead
        LOG_DEBUG(this->debug, "Got shader path " << fullShaderPath);
        shaderList.push_back(UT_StringHolder(fullShaderPath));
        layerTextures.emplace_back();
        const int k = static_cast<int>(i) - baseLayers; // the layer's number in the layers attribute
        auto addKind = [&](const char* kind) {
            layersText += (layersText.empty() ? "" : " ");
            layersText += kind;
        };

        if (itc != colorDict.end()) { // Is this a color layer?
            // It's a color node, so create the bind nodes for setting color and alpha attributes
            LOG_DEBUG(this->debug, "Layer " << layer << " is a color");
            if (numColorLayers > 0) {
                std::cerr << "Error: cannot have more than one multiproperty color layer." << std::endl;
                return ErrorCode::OTHER;
            }
            ++numColorLayers;
            multiTypes.push_back(MultiType::COLOR);
            // Create a color bind VOP
            UT_String bindNameColor;
            UT_String bindNameAlpha;
            bindNameColor.sprintf("color_layer_%d_%d", id, i);
            bindNameAlpha.sprintf("alpha_layer_%d_%d", id, i);

            UT_String attrColorName;
            UT_String attrAlphaName;
            attrColorName.sprintf("layer%d_Cd", k);
            attrAlphaName.sprintf("layer%d_alpha", k);
            addKind("color");
            
            VOP_Node* bindNodeColor = (VOP_Node*)matnetNet->createNode("bind", bindNameColor);
            if (!bindNodeColor) {
                std::cerr << "Error: could not create bind VOP" << std::endl;
                return ErrorCode::OTHER;
            }
            LOG_DEBUG(this->debug, "Created color bind node");

            VOP_Node* bindNodeAlpha = (VOP_Node*)matnetNet->createNode("bind", bindNameAlpha);
            if (!bindNodeAlpha) {
                std::cerr << "Error: could not create bind VOP" << std::endl;
                return ErrorCode::OTHER;
            }
            LOG_DEBUG(this->debug, "Created alpha bind node.");
          
            // Set the attribute name string
            bindNodeColor->setString(attrColorName, CH_STRING_LITERAL, "parmname", 0, 0.0f);
            // Pick type of attribute (20 would be color with alpha, but I'm separating them)
            bindNodeColor->setInt("parmtype", 0, 0.0f, 19);

            bindNodeAlpha->setString(attrAlphaName, CH_STRING_LITERAL, "parmname", 0, 0.0f);
            bindNodeAlpha->setInt("parmtype", 0, 0.0f, 0); // index 0 for float parameter type

            // Connect the Bind VOP output (0) to the Shader's basecolor input
            int baseColorIdx = shaderNode->getInputFromName("basecolor");
            if (baseColorIdx >= 0) {
                shaderNode->setInput(baseColorIdx, bindNodeColor, 0);
            }
            // The 3mf blend is accumulated = layer * alpha + accumulated * (1 - alpha), with the first layer
            // assumed fully opaque whatever its own alpha (Materials spec). So the first layer's alpha is
            // ignored, and on a later layer the alpha drives the layermix that puts it over the ones beneath.
            // Every layer shader stays fully opaque.
            if (!first) {
                layerAlphaNode = bindNodeAlpha;
            }
            LOG_DEBUG(this->debug, "finished color layer");
        } else if (itb != basematDict.end()) { // Is this a base material layer?
            // It's a base material node, so create the bind nodes for setting color and alpha attributes
            if (i != 0) { // base materials can only be on the first layer
                std::cerr << "Error: We have a base material layer in a multiproperty that is not on layer 0." << std::endl;
                return ErrorCode::OTHER;
            }           
            LOG_DEBUG(this->debug, "Layer " << layer << " is a basematerial");
            multiTypes.push_back(MultiType::BASE);
            // Its color is the triangle's material's display color, which base_displaycolor holds (from the
            // triangle's own index into this layer: setBaseMaterialAttrs()). It's the first layer, so opaque.
            UT_String bindNameColor;
            bindNameColor.sprintf("color_layer_%d_%d", id, i);
            VOP_Node* bindNodeColor = (VOP_Node*)matnetNet->createNode("bind", bindNameColor);
            if (!bindNodeColor) {
                std::cerr << "Error: could not create bind VOP" << std::endl;
                return ErrorCode::OTHER;
            }
            bindNodeColor->setString(UT_String("base_displaycolor"), CH_STRING_LITERAL, "parmname", 0, 0.0f);
            bindNodeColor->setInt("parmtype", 0, 0.0f, 19); // color
            int baseColorIdx = shaderNode->getInputFromName("basecolor");
            if (baseColorIdx >= 0) {
                shaderNode->setInput(baseColorIdx, bindNodeColor, 0);
            }
            LOG_DEBUG(this->debug, "finished base layer");
        } else if (itt != texture2dgroupDict.end()) { // Is this a texture layer?
            LOG_DEBUG(this->debug, "Layer " << layer << " is a texture");
            multiTypes.push_back(MultiType::TEXTURE);
            addKind("texture");
            shaderNode->setFloat("basecolor", 0, 0.0, 1.0f);
            shaderNode->setFloat("basecolor", 1, 0.0, 1.0f);
            shaderNode->setFloat("basecolor", 2, 0.0, 1.0f);
            shaderNode->setInt("basecolor_useTexture", 0, 0, 1);

            // The layer's image: one per texture2dgroup, so one for this layer of the group. layer<k>_texture names
            // it as the file has it (or the copy Read3mf made for clamp or none tiling, which the uvs were adjusted
            // to), with its alpha: whether that alpha matters is for whoever reads it to decide (3mf Materials
            // Extension: it's opaque except on a layer after the first). Above the first layer, tilestyle "none" is
            // transparent outside the image, so that copy. The shader is only a preview: as the first layer, the
            // texture must look opaque, so it gets an opaque copy.
            const TextureGroupData& textureGroup = itt->second;
            const UT_StringHolder dataPath = (!first && textureGroup.noneTexturePath.isstring())
                ? textureGroup.noneTexturePath : textureGroup.texturePath;
            std::string shaderTexture = dataPath.toStdString();
            if (first) {
                if (makeOpaqueTexture(layer, textureGroup.texturePath.toStdString(), shaderTexture)
                    != ErrorCode::SUCCESS) {
                    std::cerr << "Error: Unable to make an opaque copy of a multiproperties texture" << std::endl;
                    return ErrorCode::OTHER;
                }
            }
            layerTextures.back() = dataPath;
            shaderNode->setString(UT_String(UT_String::ALWAYS_DEEP, shaderTexture.c_str()), CH_STRING_LITERAL,
                                  "basecolor_texture", 0, 0.0f);

            // create a uv bind VOP
            UT_String bindName;
            bindName.sprintf("uv_layer_%d_%d", id, i);
            UT_String attrName;
            attrName.sprintf("layer%d_uv", k);
            VOP_Node* bindNode = (VOP_Node*)matnetNet->createNode("bind", bindName);
            if (!bindNode) {
                std::cerr << "Error: could not create bind VOP" << std::endl;
                return ErrorCode::OTHER;
            }
            LOG_DEBUG(this->debug, "Created uv bind node");
            // Set the attribute name string
            bindNode->setString(attrName, CH_STRING_LITERAL, "parmname", 0, 0.0f);
            // Pick type of attribute. Here I pick a 3-float attribute
            bindNode->setInt("parmtype", 0, 0.0f, 5); // Menu entry 5 for 2-float vector
            // Connect the Bind VOP output (0) to the Shader's uv input
            int uvIdx = shaderNode->getInputFromName("uv");
            if (uvIdx >= 0) {
                shaderNode->setInput(uvIdx, bindNode, 0);
            }

            // On a layer after the first, the texture's own alpha is how much this layer covers the ones
            // beneath. The principled shader doesn't expose the alpha it samples, so sample it again in an
            // Inline Code VOP, from the same image and the uv bind, and use that to drive the layermix.
            if (!first) {
                UT_String alphaTexName;
                alphaTexName.sprintf("alpha_texture_layer_%d_%d", id, i);
                OP_Node* alphaTexNode = matnetNet->createNode("inline", alphaTexName);
                if (!alphaTexNode) {
                    std::cerr << "Warning: could not create the Inline Code VOP for the alpha of multiproperties layer "
                              << i << " of group " << id << "; that layer will be blended as fully opaque." << std::endl;
                } else {
                    // The inline VOP's input takes its name from the bind output wired into it, the attribute name.
                    alphaTexNode->setInput(0, bindNode, 0);
                    // The image's path as a VEX string: forward slashes, quotes escaped
                    std::string vexPath;
                    for (char c : shaderTexture) {
                        if (c == '\\') {
                            vexPath += '/';
                        } else if (c == '"') {
                            vexPath += "\\\"";
                        } else {
                            vexPath += c;
                        }
                    }
                    // VEX texture() uses Houdini's (and 3mf's) uv convention, v = 0 at the bottom, so no flip here.
                    // Houdini pastes every inline VOP's code into the same shader function, so the local variable
                    // gets a name unique to this group and layer; otherwise two texture layers collide.
                    UT_String alphaCode;
                    alphaCode.sprintf("vector4 texclr_%d_%d = texture(\"%s\", $%s.x, $%s.y);\n$alpha = texclr_%d_%d.w;",
                                      id, (int)i, vexPath.c_str(), attrName.buffer(), attrName.buffer(), id, (int)i);
                    // CH_STRING_LITERAL, so the $ names are kept as written and not expanded as variables.
                    alphaTexNode->setString(alphaCode, CH_STRING_LITERAL, "code", 0, 0.0f);
                    alphaTexNode->setString(UT_String("alpha"), CH_STRING_LITERAL, "outname1", 0, 0.0f);
                    alphaTexNode->setString(UT_String("float"), CH_STRING_LITERAL, "outtype1", 0, 0.0f);
                    LOG_DEBUG(this->debug, "Created alpha texture node with code " << alphaCode);
                    layerAlphaNode = alphaTexNode;
                }
            }


        } else {
            LOG_DEBUG(this->debug, "Layer " << layer << " is an unsupported resource type (not color/basematerial/texture).");
            multiTypes.push_back(MultiType::UNSUPPORTED);
        }
        if (first) {
            first = false;
            previousNode = shaderNode;
            lastShaderNode = shaderNode;
            LOG_DEBUG(this->debug, "finished texture layer");
            continue;
        }
        // Hook up the previous node to this node
        UT_String mixName;
        mixName.sprintf("mix_layer_%d_%d", id, i);
        OP_Node* layerMix = ((OP_Network*) matnetNode)->createNode("layermix", mixName);
        if (!layerMix) {
            std::cerr << "Error: unable to create layermix node for multiproperties." << std::endl;
            return ErrorCode::OTHER;
        }
        lastShaderNode = layerMix;

        int inputAIdx = layerMix->getInputFromName("A");
        int inputBIdx = layerMix->getInputFromName("B");
        int previousOutputIdx = previousNode->getOutputFromName("layer");
        int shaderOutputIdx = shaderNode->getOutputFromName("layer");
        if (inputAIdx >= 0 && inputBIdx >= 0 && previousOutputIdx >= 0 && shaderOutputIdx >= 0) {
            layerMix->setInput(inputAIdx, previousNode, previousOutputIdx);
            layerMix->setInput(inputBIdx, shaderNode, shaderOutputIdx);
        } else {
            std::cerr << "Error: layerMix ports not found" << std::endl;
        }
        layerMix->setRender(true);
        layerMix->setDisplay(true);
        // How much of this layer goes over the accumulated layers beneath: a color layer's per-vertex alpha
        // (its bind), or a texture layer's alpha sampled from the image (the inline VOP's "alpha" output).
        if (layerAlphaNode) {
            int mixAlphaIdx = layerMix->getInputFromName("alpha");
            int alphaOutIdx = layerAlphaNode->getOutputFromName("alpha");
            if (alphaOutIdx < 0) {
                alphaOutIdx = 0; // A bind's value is its first output.
            }
            if (mixAlphaIdx >= 0) {
                layerMix->setInput(mixAlphaIdx, layerAlphaNode, alphaOutIdx);
            } else {
                std::cerr << "Warning: layermix alpha input not found; multiproperties layer " << i
                          << " of group " << id << " will be blended as fully opaque." << std::endl;
                layerMix->setFloat("alpha", 0, 0, 1.0f);
            }
        } else {
            layerMix->setFloat("alpha", 0, 0, 1.0f);
        }
        layerMix->setInt("surfacemode", 0, 0, 0);
        layerMix->setInt("dispmode", 0, 0, 0);
        //if (layerMix->getDisplay()) {
            //LOG_DEBUG(this->debug, "Yah! display set!"); // XXXXX But we're not seeing it set!
        //}
        previousNode = layerMix;
        LOG_DEBUG(this->debug, "finished texture layer");
    }
    
    // Initialize the layout engine for the network
    OP_Layout layoutEngine(matnetNet);

    // Tell the engine to look at all nodes in this network
    // We use the parent's child list to add everything
    for (int i = 0; i < matnetNet->getNchildren(); ++i) {
        OP_Node* child = matnetNet->getChild(i);
        if (child) {
            // OP_Layout works with OP_NetworkBoxItem (which OP_Node inherits from)
            layoutEngine.addLayoutItem(child);
        }
    }

    // Execute the layout
    // OP_LAYOUT_TOP_TO_BOT is the standard Houdini vertical flow
    layoutEngine.layoutOps(OP_LAYOUT_RIGHT_TO_LEFT, nullptr);

    LOG_DEBUG(this->debug, "stop 5");

    multiDict[id].id = id;
    multiDict[id].multiTypes = multiTypes;
    multiDict[id].multiPids = layersList;
    multiDict[id].multiShaders = shaderList;
    multiDict[id].baseLayers = baseLayers;
    multiDict[id].lastShaderPath = lastShaderNode->getFullPath().toStdString();
    multiDict[id].layersText = layersText;
    multiDict[id].layerTextures = layerTextures;
    multiDict[id].lastShader = lastShaderNode->getFullPath();
    
    LOG_DEBUG(this->debug, "Last shader name is " << multiDict[id].lastShader);

    LOG_DEBUG(this->debug, "For multiproperties group " << id);
    for (int resourceID : layersList) {
        LOG_DEBUG(this->debug, "    ID " << resourceID);
    }
    LOG_DEBUG(this->debug, "stop 6");
    LOG_DEBUG(this->debug, "For shader list ");
    //for (const auto &thisShader : shaderList) {
        //LOG_DEBUG(this->debug, "    SHADER " << thisShader.toStdString());
    //}

    // --------

    // Now handle each of the multi elements
    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    // XXX Should I insist it have at least one multi? Two? Check spec.
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        LOG_DEBUG(this->debug, "     Got tagname " << tag_name);
        if (tag_name == "m:multi") {
            const char* pindices_cstr = descendant->Attribute("pindices");
            if (pindices_cstr == nullptr) {
                std::cerr << "Error: A multiproperties has no list of pindices." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            // Get the list of indices for this multi element
            std::vector<int> pindicesList;
            while (pindices_cstr && *pindices_cstr) {
                char* next;
                long val = std::strtol(pindices_cstr, &next, 10); // Base 10
                
                // If next == pindices_cstr, we didn't find a number
                if (pindices_cstr == next) {
                    break;
                }
                pindicesList.push_back(static_cast<int>(val));
                pindices_cstr = next; // Move the pointer to the start of the next number
            }
	    // The 3MF Materials spec: if the pindices list is shorter than the pids list, consumers MUST use an
	    // index of zero for the pindices that are missing. (Extra pindices MUST be ignored, which happens on
	    // its own since everything that uses pindices only looks at one per layer.)
	    if (pindicesList.size() < layersList.size()) {
		pindicesList.resize(layersList.size(), 0);
	    }

            /*
            // Use this instead of the previous loop to avoid a problem if there's a trailing space
            // that strtol misses and then next gets set to that space... XXXX
            UT_String pindicesStr(pindices_cstr);
            UT_WorkArgs args;
            pindicesStr.tokenize(args, " "); // Splitting by spaces

            for (int i = 0; i < args.getArgc(); ++i) {
                pindicesList.push_back(SYSatoi(args[i]));
            }
            */
            multiDict[id].multiPindices.push_back(std::move(pindicesList));
        } else {
            std::cerr << "We found a non-multi tag " << tag_name << " in the multiproperties section of the object." << std::endl;
            return ErrorCode::BAD_3MF;
        }
        descendant = descendant->NextSiblingElement();
    }


    // The viewport preview of a stack with a texture (its entries are known now)
    if (makeMultiPreview(id) != ErrorCode::SUCCESS) {
        return ErrorCode::OTHER;
    }

    // --------
    printMap(multiDict, "multiDict", this->debug);

    LOG_DEBUG(this->debug, "Exiting handleMultiproperties");

    return ErrorCode::SUCCESS;
}

//
// The viewport preview of a multiproperties group. Houdini's viewport can't show a layermix network's blend (it shows
// the bottom layer), so the group's top node is set to show something it can:
//
// - Without a texture layer: the triangles' Cd, which holds the blend (OpenGL parameter ogl_use_geo_color).
// - With one: an opaque image of the whole stack, baked here (<stem>_preview<id>.png, next to the top texture), shown
//   as an OpenGL texture (ogl_tex1). The image is in the top texture layer's coordinates. Each other texture layer's
//   coordinates are fitted to those by one affine map, from the group's entries, and each layer is sampled at its
//   own coordinates and blended bottom to top in linear light, as the 3mf blend is (the first layer opaque). The
//   textures are the ones the layers use (layer<k>_texture), which Read3mf has already made into images that just
//   repeat (mirror, clamp and none tiling done in the image), so they are sampled with wrap. Where the top layer's
//   coordinates fit in one tile, the image is that tile and the viewport uses the layer's own uvs (layer<k>_uv);
//   otherwise the image covers their whole range and the viewport uses preview_uv, those uvs rescaled to it (set in
//   handleTriangle()). Renders use the network, not this.
//
// Color layers are taken from the group's first entry. The preview is only approximate, and the node says so,
// where they differ between entries, where one affine map doesn't fit a texture layer's coordinates, or where the
// image would need more than PREVIEW_MAX pixels on a side.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::makeMultiPreview(int id) {
    auto itm = this->multiDict.find(id);
    if (itm == this->multiDict.end()) {
        return ErrorCode::SUCCESS;
    }
    MultiData& multi = itm->second;
    multi.previewUV = false;
    if (!this->viewportPreview) {
        return ErrorCode::SUCCESS;  // the viewport shows the bottom layer
    }
    const size_t layerCount = multi.multiTypes.size();
    int top = -1;  // the top texture layer
    for (size_t i = 0; i < layerCount; ++i) {
        if (multi.multiTypes[i] == MultiType::TEXTURE) {
            top = static_cast<int>(i);
        }
    }
    if (multi.multiPindices.empty() || multi.lastShaderPath.empty() || multi.multiPids.size() != layerCount) {
        return ErrorCode::SUCCESS;  // nothing to preview
    }
    auto pythonText = [](const std::string& text) {
        std::string quoted = "'";
        for (char c : text) {
            if (c == '\\') {
                quoted += '/';
            } else if (c == '\'') {
                quoted += "\\'";
            } else {
                quoted += c;
            }
        }
        return quoted + "'";
    };
    if (top < 0) {
        // No texture: the triangles' Cd holds the blend (handleTriangle()), so the top node shows the geometry's
        // color instead of the bottom layer's (OpenGL parameter ogl_use_geo_color, added as a spare parameter)
        std::string script;
        script += "import hou\n";
        script += "n = hou.node(" + pythonText(multi.lastShaderPath) + ")\n";
        script += "if n is not None:\n";
        script += "    g = n.parmTemplateGroup()\n";
        script += "    if g.find('ogl_use_geo_color') is None:\n";
        script += "        g.append(hou.ToggleParmTemplate('ogl_use_geo_color', 'Enable Geometry Color', "
                  "default_value=True))\n";
        script += "        n.setParmTemplateGroup(g)\n";
        script += "    n.parm('ogl_use_geo_color').set(1)\n";
        {
            PY_InterpreterAutoLock pyLock;
            PYrunPythonStatements(script.c_str());
        }
        LOG_DEBUG(this->debug, "Viewport preview of group " << id << ": geometry color");
        return ErrorCode::SUCCESS;
    }

    // The layers: a color (from the first entry), or a texture with its coordinates, image, and affine map from the
    // top layer's coordinates (u' = a[0][0] u + a[0][1] v + a[0][2], v' = a[1][0] u + a[1][1] v + a[1][2])
    struct PreviewLayer {
        bool texture = false;
        PixelColor color = DEFAULT_COLOR;
        const std::vector<UT_Vector2>* coords = nullptr;
        std::string path;
        unsigned char* data = nullptr;
        int width = 0;
        int height = 0;
        double a[2][3] = {{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}};
    };
    std::vector<PreviewLayer> layers(layerCount);
    struct ImagesFreer {  // the loaded images are freed however this returns
        std::vector<PreviewLayer>& layers;
        ~ImagesFreer() {
            for (PreviewLayer& layer : layers) {
                if (layer.data != nullptr) {
                    stbi_image_free(layer.data);
                }
            }
        }
    } imagesFreer{layers};
    bool approximate = false;
    const size_t entryCount = multi.multiPindices.size();
    auto indexOf = [&](size_t e, size_t i) {
        return (i < multi.multiPindices[e].size()) ? multi.multiPindices[e][i] : 0;
    };
    for (size_t i = 0; i < layerCount; ++i) {
        PreviewLayer& layer = layers[i];
        const int pid = multi.multiPids[i];
        if (multi.multiTypes[i] == MultiType::TEXTURE) {
            auto itt = this->texture2dgroupDict.find(pid);
            if (itt == this->texture2dgroupDict.end() || i >= multi.layerTextures.size()) {
                return ErrorCode::SUCCESS;  // reported where the triangles are read
            }
            layer.texture = true;
            layer.coords = &itt->second.coords;
            layer.path = multi.layerTextures[i].toStdString();
            continue;
        }
        const std::vector<PixelColor>* colors = nullptr;
        if (multi.multiTypes[i] == MultiType::COLOR) {
            auto itc = this->colorDict.find(pid);
            colors = (itc != this->colorDict.end()) ? &itc->second : nullptr;
        } else if (multi.multiTypes[i] == MultiType::BASE) {
            auto itb = this->basematDict.find(pid);
            colors = (itb != this->basematDict.end()) ? &itb->second : nullptr;
        }
        if (colors == nullptr || colors->empty()) {
            continue;  // DEFAULT_COLOR
        }
        auto colorAt = [&](size_t e) {
            const int index = indexOf(e, i);
            return (index >= 0 && index < static_cast<int>(colors->size())) ? (*colors)[index] : DEFAULT_COLOR;
        };
        layer.color = colorAt(0);
        for (size_t e = 1; e < entryCount && !approximate; ++e) {
            const PixelColor other = colorAt(e);
            if ((other.rgb - layer.color.rgb).length() > 1e-5f || std::fabs(other.a - layer.color.a) > 1e-5f) {
                approximate = true;
            }
        }
    }

    // The top layer's coordinates at each entry, and their range
    auto coordAt = [&](const PreviewLayer& layer, size_t e, size_t i, UT_Vector2& uv) {
        const int index = indexOf(e, i);
        if (index < 0 || index >= static_cast<int>(layer.coords->size())) {
            return false;
        }
        uv = (*layer.coords)[index];
        return true;
    };
    const PreviewLayer& topLayer = layers[top];
    double minU = std::numeric_limits<double>::infinity();
    double minV = minU;
    double maxU = -minU;
    double maxV = -minU;
    for (size_t e = 0; e < entryCount; ++e) {
        UT_Vector2 uv;
        if (coordAt(topLayer, e, top, uv)) {
            minU = std::min(minU, static_cast<double>(uv[0]));
            maxU = std::max(maxU, static_cast<double>(uv[0]));
            minV = std::min(minV, static_cast<double>(uv[1]));
            maxV = std::max(maxV, static_cast<double>(uv[1]));
        }
    }
    if (!(minU <= maxU) || !(minV <= maxV)) {
        return ErrorCode::SUCCESS;  // no coordinates to go on
    }

    // The image covers one tile where the coordinates fit in one, else their range
    double domainU = std::floor(minU);
    double domainV = std::floor(minV);
    double extentU = 1.0;
    double extentV = 1.0;
    if (maxU - domainU > 1.0 + 1e-6 || maxV - domainV > 1.0 + 1e-6) {
        multi.previewUV = true;
        domainU = minU;
        domainV = minV;
        extentU = (maxU - minU > 1e-6) ? maxU - minU : 1.0;
        extentV = (maxV - minV > 1e-6) ? maxV - minV : 1.0;
    }

    // Each other texture layer's affine map, fitted by least squares to the entries, and checked against them
    for (size_t i = 0; i < layerCount; ++i) {
        PreviewLayer& layer = layers[i];
        if (!layer.texture || static_cast<int>(i) == top) {
            continue;
        }
        // Normal equations: M = sum of [u v 1]^T [u v 1], r[d] = sum of [u v 1]^T times output coordinate d
        double m[3][3] = {};
        double r[2][3] = {};
        size_t used = 0;
        for (size_t e = 0; e < entryCount; ++e) {
            UT_Vector2 from;
            UT_Vector2 to;
            if (!coordAt(topLayer, e, top, from) || !coordAt(layer, e, i, to)) {
                continue;
            }
            const double x[3] = {from[0], from[1], 1.0};
            for (int j = 0; j < 3; ++j) {
                for (int k = 0; k < 3; ++k) {
                    m[j][k] += x[j] * x[k];
                }
                r[0][j] += x[j] * to[0];
                r[1][j] += x[j] * to[1];
            }
            ++used;
        }
        if (used == 0) {
            approximate = true;
            continue;
        }
        auto det3 = [](const double q[3][3]) {
            return q[0][0] * (q[1][1] * q[2][2] - q[1][2] * q[2][1])
                 - q[0][1] * (q[1][0] * q[2][2] - q[1][2] * q[2][0])
                 + q[0][2] * (q[1][0] * q[2][1] - q[1][1] * q[2][0]);
        };
        const double det = det3(m);
        const double scale = (m[0][0] + m[1][1] + m[2][2]) / 3.0;
        if (std::fabs(det) > 1e-12 * std::max(1.0, scale * scale * scale)) {
            for (int d = 0; d < 2; ++d) {
                for (int j = 0; j < 3; ++j) {  // Cramer's rule: column j replaced by r[d]
                    double q[3][3];
                    for (int a = 0; a < 3; ++a) {
                        for (int b = 0; b < 3; ++b) {
                            q[a][b] = (b == j) ? r[d][a] : m[a][b];
                        }
                    }
                    layer.a[d][j] = det3(q) / det;
                }
            }
        } else {
            // Too few distinct coordinates for a full fit: the same coordinates, shifted
            layer.a[0][0] = 1.0;
            layer.a[0][1] = 0.0;
            layer.a[1][0] = 0.0;
            layer.a[1][1] = 1.0;
            layer.a[0][2] = (r[0][2] - m[0][2]) / static_cast<double>(used);
            layer.a[1][2] = (r[1][2] - m[1][2]) / static_cast<double>(used);
        }
    }

    // Load the images. A layer's map must fit to within half a pixel of its image.
    for (size_t i = 0; i < layerCount; ++i) {
        PreviewLayer& layer = layers[i];
        if (!layer.texture) {
            continue;
        }
        int channels = 0;
        layer.data = stbi_load(layer.path.c_str(), &layer.width, &layer.height, &channels, 4);
        if (layer.data == nullptr || layer.width <= 0 || layer.height <= 0) {
            this->addReadWarning("Couldn't load the texture " + layer.path + " of multiproperties group "
                + std::to_string(id) + " to make its viewport preview, so the viewport shows only its bottom layer. "
                "Renders aren't affected.");
            return ErrorCode::SUCCESS;
        }
        if (static_cast<int>(i) == top) {
            continue;
        }
        for (size_t e = 0; e < entryCount && !approximate; ++e) {
            UT_Vector2 from;
            UT_Vector2 to;
            if (!coordAt(topLayer, e, top, from) || !coordAt(layer, e, i, to)) {
                continue;
            }
            const double u = layer.a[0][0] * from[0] + layer.a[0][1] * from[1] + layer.a[0][2];
            const double v = layer.a[1][0] * from[0] + layer.a[1][1] * from[1] + layer.a[1][2];
            if (std::fabs(u - to[0]) * layer.width > 0.5 || std::fabs(v - to[1]) * layer.height > 0.5) {
                approximate = true;
            }
        }
    }

    // The image's size: enough pixels that no texture loses detail across the area it covers
    double needW = 1.0;
    double needH = 1.0;
    for (const PreviewLayer& layer : layers) {
        if (!layer.texture) {
            continue;
        }
        // The extent, in this layer's coordinates, of the image's area: its corners mapped
        double lowU = std::numeric_limits<double>::infinity();
        double lowV = lowU;
        double highU = -lowU;
        double highV = -lowU;
        for (int corner = 0; corner < 4; ++corner) {
            const double u = domainU + ((corner & 1) ? extentU : 0.0);
            const double v = domainV + ((corner & 2) ? extentV : 0.0);
            const double mu = layer.a[0][0] * u + layer.a[0][1] * v + layer.a[0][2];
            const double mv = layer.a[1][0] * u + layer.a[1][1] * v + layer.a[1][2];
            lowU = std::min(lowU, mu);
            highU = std::max(highU, mu);
            lowV = std::min(lowV, mv);
            highV = std::max(highV, mv);
        }
        needW = std::max(needW, (highU - lowU) * layer.width);
        needH = std::max(needH, (highV - lowV) * layer.height);
    }
    if (needW > PREVIEW_MAX + 0.5 || needH > PREVIEW_MAX + 0.5) {
        approximate = true;
    }
    const int width = static_cast<int>(std::ceil(std::min(needW, static_cast<double>(PREVIEW_MAX)) - 1e-6));
    const int height = static_cast<int>(std::ceil(std::min(needH, static_cast<double>(PREVIEW_MAX)) - 1e-6));

    // A texture's color at (u, v): bilinear, repeating, with v = 0 at the bottom of the image (stb_image's row 0 is
    // the top). RGB linear if convertSRGB, alpha as it is.
    auto sample = [&](const PreviewLayer& layer, double u, double v, UT_Vector3& rgb, float& alpha) {
        const double x = u * layer.width - 0.5;
        const double y = (1.0 - v) * layer.height - 0.5;
        const double fx = std::floor(x);
        const double fy = std::floor(y);
        const float tx = static_cast<float>(x - fx);
        const float ty = static_cast<float>(y - fy);
        auto wrap = [](long long n, int size) {
            const long long m = n % size;
            return static_cast<int>(m < 0 ? m + size : m);
        };
        const int x0 = wrap(static_cast<long long>(fx), layer.width);
        const int x1 = wrap(static_cast<long long>(fx) + 1, layer.width);
        const int y0 = wrap(static_cast<long long>(fy), layer.height);
        const int y1 = wrap(static_cast<long long>(fy) + 1, layer.height);
        float value[4];
        for (int c = 0; c < 4; ++c) {
            auto px = [&](int px_x, int px_y) {
                return layer.data[(static_cast<size_t>(px_y) * layer.width + px_x) * 4 + c] / 255.0f;
            };
            const float top_ = px(x0, y0) * (1.0f - tx) + px(x1, y0) * tx;
            const float bottom = px(x0, y1) * (1.0f - tx) + px(x1, y1) * tx;
            value[c] = top_ * (1.0f - ty) + bottom * ty;
        }
        rgb = UT_Vector3(value[0], value[1], value[2]);
        if (this->convertSRGB) {
            rgb = UT_Vector3(srgbToLinear(rgb[0]), srgbToLinear(rgb[1]), srgbToLinear(rgb[2]));
        }
        alpha = value[3];
    };

    // Bake: row 0 is the top of the image, the high end of v
    std::vector<unsigned char> image(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    for (int row = 0; row < height; ++row) {
        const double v = domainV + extentV * (1.0 - (row + 0.5) / height);
        for (int col = 0; col < width; ++col) {
            const double u = domainU + extentU * ((col + 0.5) / width);
            UT_Vector3 result(1.0f, 1.0f, 1.0f);
            for (size_t i = 0; i < layerCount; ++i) {
                const PreviewLayer& layer = layers[i];
                UT_Vector3 rgb = layer.color.rgb;
                float alpha = layer.color.a;
                if (layer.texture) {
                    const double lu = layer.a[0][0] * u + layer.a[0][1] * v + layer.a[0][2];
                    const double lv = layer.a[1][0] * u + layer.a[1][1] * v + layer.a[1][2];
                    sample(layer, lu, lv, rgb, alpha);
                }
                if (i == 0) {
                    result = rgb;  // the first layer is opaque
                } else {
                    result = rgb * alpha + result * (1.0f - alpha);
                }
            }
            unsigned char* px = image.data() + (static_cast<size_t>(row) * width + col) * 4;
            for (int c = 0; c < 3; ++c) {
                const float value = this->convertSRGB ? linearToSRGB(result[c]) : SYSclamp(result[c], 0.0f, 1.0f);
                px[c] = static_cast<unsigned char>(value * 255.0f + 0.5f);
            }
            px[3] = 255;
        }
    }
    std::string dir;
    std::string stem;
    std::string suffix;
    getFileInfo(topLayer.path, dir, stem, suffix);
    std::string previewPath;
    if (!writeNewTexture(dir, stem, ".png", "_preview" + std::to_string(id), width, height, 4, image.data(),
                         width * 4, previewPath, this->debug)) {
        multi.previewUV = false;
        this->addReadWarning("Couldn't write the viewport preview of multiproperties group " + std::to_string(id)
            + ", so the viewport shows only its bottom layer. Renders aren't affected.");
        return ErrorCode::SUCCESS;
    }
    multi.previewLayer = top - multi.baseLayers;
    multi.previewMin = UT_Vector2(static_cast<float>(domainU), static_cast<float>(domainV));
    multi.previewExtent = UT_Vector2(static_cast<float>(extentU), static_cast<float>(extentV));

    // The top node shows it: OpenGL texture parameters (Houdini's ogl_ rendering properties), added as spare
    // parameters
    const std::string uvName = multi.previewUV ? std::string("preview_uv")
                                               : "layer" + std::to_string(multi.previewLayer) + "_uv";
    std::string script;
    script += "import hou\n";
    script += "n = hou.node(" + pythonText(multi.lastShaderPath) + ")\n";
    script += "if n is not None:\n";
    script += "    g = n.parmTemplateGroup()\n";
    script += "    if g.find('ogl_numtex') is None:\n";
    script += "        f = hou.FolderParmTemplate('ogl_numtex', 'Diffuse Texture Layers', "
              "folder_type=hou.folderType.MultiparmBlock)\n";
    script += "        f.addParmTemplate(hou.ToggleParmTemplate('ogl_use_tex#', 'Use Diffuse Map #', default_value=True))\n";
    script += "        f.addParmTemplate(hou.StringParmTemplate('ogl_tex#', 'Texture #', 1, "
              "string_type=hou.stringParmType.FileReference))\n";
    script += "        f.addParmTemplate(hou.StringParmTemplate('ogl_texuvset#', 'UV Set #', 1, default_value=('uv',)))\n";
    script += "        g.append(f)\n";
    script += "        n.setParmTemplateGroup(g)\n";
    script += "    n.parm('ogl_numtex').set(1)\n";
    script += "    n.parm('ogl_use_tex1').set(1)\n";
    script += "    n.parm('ogl_tex1').set(" + pythonText(previewPath) + ")\n";
    script += "    n.parm('ogl_texuvset1').set(" + pythonText(uvName) + ")\n";
    {
        PY_InterpreterAutoLock pyLock;
        PYrunPythonStatements(script.c_str());
    }
    LOG_DEBUG(this->debug, "Viewport preview of group " << id << ": " << previewPath << " (" << width << " x "
        << height << ", uv set " << uvName << ")");

    if (approximate) {
        this->addReadWarning("The viewport shows multiproperties group " + std::to_string(id) + " approximately: its "
            "colors vary across its triangles, its textures' coordinates don't line up with one another, or its "
            "preview would need more than " + std::to_string(PREVIEW_MAX) + " pixels on a side. Render (the Render "
            "View, for example) for the exact look.");
    }
    return ErrorCode::SUCCESS;
}


//
// Parse the build entry for the tree to see what objects should be present as
// part of the build and what their transforms should be. We'll create and record this info in a dictionary
// and then apply it later to the items themselves.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleBuild(XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleBuild");

    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    while (descendant != nullptr) {
        int objectID;
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        if (tag_name == "item") {
            const char* objectID_cstr = descendant->Attribute("objectid");
            if (!objectID_cstr) {
                std::cerr << "Error: A build item has no object id." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            try {
                objectID = std::stoi(objectID_cstr);
            } catch (const std::invalid_argument& e) { // if string can't be converted
                std::cerr << "Error: An objectID in a build item was not a valid integer: " << e.what() << std::endl;
                return ErrorCode::BAD_3MF;
            }
            // Same as for components: we only read the root model file.
            std::string otherFile;
            if (refersToOtherModelFile(descendant, this->rootModelPart, otherFile)) {
                std::string msg = "A build item refers to object " + std::to_string(objectID) + " in the model file '"
                    + otherFile + "', which wasn't read. This shouldn't happen; please report it with the file.";
                std::cerr << "Error: " << msg << std::endl;
                this->addError(SOP_MESSAGE, msg.c_str());
                return ErrorCode::BAD_3MF;
            }
            const char* transform_cstr = descendant->Attribute("transform");
            UT_Matrix4 transform;
            if (!transform_cstr) {
                // The object is listed, so we need to instantiate it, but it has no transform.
                // We record an identity transform for it as a sort of empty transform, since we
                // always look first to see if it's an identity transform to avoid applying it
                // unnecessarily.
                transform.identity();
            } else {
                // Convert transform string to transform
                LOG_DEBUG(false, "Got new transform string " << transform_cstr);
                bool success;
                success = parseTransformString(transform_cstr, transform);
                if (!success) {
                    std::cerr << "Error: Could not parse transform string for build item." << std::endl;
                    return ErrorCode::BAD_3MF;
                }
            }
            this->buildItems.push_back({objectID, transform});
            LOG_DEBUG(false, "Just inserted a transform for objectID " << objectID);

            // Currently we ignore the following. Not sure if this is important for Houdini's purposes. XXX
            const char* partnumber_cstr = descendant->Attribute("partnumber");
            if (partnumber_cstr) {
                std::cerr << "Warning: We ignore part numbers in the build info for an object." << std::endl;
            }
            const char* metadatagroup_cstr = descendant->Attribute("metadatagroup");
            if (metadatagroup_cstr) {
                std::cerr << "Warning: We ignore metadatagroup info in the build info for an object." << std::endl;
            }
        } else {
            std::cerr << "Warning: Unknown tagname " << tag_name << " in build section." << std::endl;
        }
        descendant = descendant->NextSiblingElement();
    }

    LOG_DEBUG(this->debug, "Exiting handleBuild");

    return ErrorCode::SUCCESS;
}


//
// Get the color at a particular pixel of a texture.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::colorFromTexture(const TextureGroupData &textureData, int pindex, PixelColor &returnColor) {
    LOG_DEBUG(this->debug, "Entering colorFromTexture");
    std::string texturePathFs;
    texturePathFs = textureData.texturePath; 

    const std::vector<UT_Vector2>& coordArray = textureData.coords;
    if (pindex < 0 || static_cast<int>(coordArray.size()) <= pindex) {
        std::cerr << "Error: Index into array of texture coordinates is out of bounds." << std::endl;
        LOG_DEBUG(false, "pindex is " << pindex << " and size of coordArray is " << coordArray.size());
        return ErrorCode::BAD_3MF;
    }
    const UT_Vector2 uvcoords = coordArray[pindex];
    LOG_DEBUG(false, "In handle object we got default texture coords of [" << uvcoords);
    
    if (colormap(texturePathFs, uvcoords, returnColor, this->debug) != ErrorCode::SUCCESS) {
        std::cerr << "Unable to get color of pixel in default texture for an object " << std::endl;
        return ErrorCode::OTHER;
    }
    // Texture pixels are sRGB-encoded 8-bit values, just like the 3mf colors. Alpha is left as it is.
    if (this->convertSRGB) {
        decodeSRGB(returnColor);
    }
    LOG_DEBUG(this->debug, "Got color " << returnColor);
    LOG_DEBUG(this->debug, "Returning from colorFromTexture");

    return ErrorCode::SUCCESS;
}


//
// Get the color at a particular multiproperties setting.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::colorFromMulti(const MultiData &multiData, int pindex, PixelColor &returnColor) {
    LOG_DEBUG(this->debug, "Entering colorFromMulti");

    if (pindex < 0 || pindex >= static_cast<int>(multiData.multiPindices.size())) {
        std::cerr << "Error: Index " << pindex << " into multiproperties group " << multiData.id
            << " is out of range." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    // References, not copies: this runs three times for every triangle of a multiproperties group without textures
    const std::vector<int>& layerList = multiData.multiPids;
    const std::vector<MultiType>& multiTypes = multiData.multiTypes;
    const std::vector<int>& pindices = multiData.multiPindices[pindex];
    std::vector<PixelColor> colorsToBlend;
    colorsToBlend.reserve(layerList.size());

    LOG_DEBUG(this->debug, "We have layer list size of " << layerList.size());

    for (size_t i = 0; i < layerList.size(); ++i) {
        LOG_DEBUG(this->debug, "Cycle " << i);
        const int pid = layerList[i];
        const int index = (i < pindices.size()) ? pindices[i] : 0;
        if (multiTypes[i] == MultiType::COLOR) {
            auto itc = colorDict.find(pid);
            if (itc == colorDict.end() || index < 0 || index >= static_cast<int>(itc->second.size())) {
                std::cerr << "Error: Invalid colorgroup id or index in multiproperties layer." << std::endl;
                return ErrorCode::OTHER;
            }
            colorsToBlend.push_back(itc->second[index]);
        } else if (multiTypes[i] == MultiType::BASE) {
            auto itb = basematDict.find(pid);
            if (itb == basematDict.end() || index < 0 || index >= static_cast<int>(itb->second.size())) {
                std::cerr << "Error: Invalid basemat id or index in multiproperties layer." << std::endl;
                return ErrorCode::OTHER;
            }
            colorsToBlend.push_back(itb->second[index]);
        } else if (multiTypes[i] == MultiType::TEXTURE) {
            auto itt = texture2dgroupDict.find(pid);
            if (itt == texture2dgroupDict.end()) {
                std::cerr << "Error: Invalid texture group id in multiproperties layer." << std::endl;
                return ErrorCode::OTHER;
            }
            PixelColor color;
            ErrorCode err;
            // Above the first layer, tilestyle "none" is transparent outside the image, so sample that copy.
            if (i > 0 && itt->second.noneTexturePath.isstring()) {
                TextureGroupData noneInfo = itt->second;
                noneInfo.texturePath = noneInfo.noneTexturePath;
                err = colorFromTexture(noneInfo, index, color);
            } else {
                err = colorFromTexture(itt->second, index, color);
            }
            if (err != ErrorCode::SUCCESS) {
                std::cerr << "Error: Could not get color from texture pixel" << std::endl;
                return ErrorCode::OTHER;
            }
            LOG_DEBUG(this->debug, "Got color from texture " << color);
            colorsToBlend.push_back(color);
        } else {
            LOG_DEBUG(this->debug, "Whatever this multitype is, we don't handle it");
            std::string msg = unsupportedLayerMessage(this->compositeIds, multiData.id, pid);
            std::cerr << "Error: " << msg << std::endl;
            this->addError(SOP_MESSAGE, msg.c_str());
            return ErrorCode::OTHER;
        }
    }

    LOG_DEBUG(this->debug, "Ending with blendColors of ");
    if (colorsToBlend.empty()) {
        std::cerr << "Error: A multiproperties group has no layers to blend." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    if (colorsToBlend.size() < 2) {
        std::cerr << "Error: there weren't enough layers of colors to blend them." << std::endl;
    }
    // The 3mf Materials spec assumes the first layer is fully opaque, whatever its own alpha says.
    returnColor = colorsToBlend[0];
    returnColor.a = 1.0f;
    for (size_t i = 1; i < colorsToBlend.size(); ++i) {
        LOG_DEBUG(this->debug, "    (" << colorsToBlend[i] << ")\n");
        //returnColor = blendColors(returnColor, colorsToBlend[i]);
        returnColor = blend3mfLayer(returnColor, colorsToBlend[i]);
    }

    LOG_DEBUG(this->debug, "Eventual return color is " << returnColor);
    LOG_DEBUG(this->debug, "Returning from colorFromMulti");

    return ErrorCode::SUCCESS;
}


//
// Parse the the object and set up a few Houdini data structures.
// In particular, set up the default color for the part in case there are triangles without
// color or texture. Then go on to handle the child elements of the object.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleObject(XMLElement* element) {

    LOG_DEBUG(this->debug, "Entering handleObject");

    const char* id_cstr = element->Attribute("id");
    if (id_cstr == nullptr) {
        std::cerr << "Error: An object has no id." << std::endl;
        return ErrorCode::BAD_3MF;
    }

    // Get the object ID
    int id = -1;
    try {
        id = std::stoi(id_cstr);
    } catch (const std::exception& e) {
        // Handle case where 'id' exists but is not a valid integer
        std::cerr << "Error: Object ID is not a valid integer." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    LOG_DEBUG(this->debug, "for objectID " << id);

    if (objectDict.count(id) == 0) {
        ObjectData* data = new ObjectData(); // This is our only "new" of this object. We do the clean-up in clearData().
        data->id = id;
        const char *objName = element->Attribute("name");
        data->name = objName ? objName : "";
        data->modelFile = this->currentModelPart;
        data->fileObjectId = id;
        element->QueryIntAttribute("read3mf_fileid", &data->fileObjectId); // set on objects from other model files
        objectDict[id] = data; // Store the ptr not the whole thing in case of resizing of the dictionary
        LOG_DEBUG(this->debug, "Created objectID entry for object " << id);

        // Without build instructions, which objects get placed is decided once all of them have been read (see
        // parseModel()), since only then do we know which ones are used as components of others.
        LOG_DEBUG(false, "This is a new object to us: " << id);
    } else {
        LOG_DEBUG(false, "We've seen this object before: " << id);
    }

    // Get the type
    const char* type_cstr = element->Attribute("type");
    if (type_cstr != nullptr) {
        std::string type(type_cstr);
        if (!type.empty()) {
            if (type == "other") {
                std::cerr << "Warning: Object id " << id << " has type 'other' which we do not handle yet." << std::endl;
            } else if (type == "solidsupport" || type == "support" || type == "surface") {
                std::cerr << "Warning: Object id " << id << " has type '" << type << "' for which we do nothing special yet. Rendering is considered application-dependent." << std::endl;
            } else if (type == "model") {
                LOG_DEBUG(false, "Object id " << id << " has type 'model'.");
            } else {
                std::cerr << "Warning: Object id " << id << " has an unkown type '" + type + "'! Results might be peculiar." << std::endl;
            }
        }
    }
    /* XXX Not sure what we would do with a thumbnail anyway?
    const char* thumbnail_cstr = element->Attribute("thumbnail");
    if (thumbnail_cstr != nullptr) {
        std::string thumbnail(thumbnail_cstr);
        if (!thumbnail.empty()) {
            std::cerr << "Warning: Object id " << id << " has a thumbnail, which we ignore." << std::endl;
        }
    }
    */
    // The 3mf part numbers are strings, not integers, so even weird characters are allowed in them.
    const char* partnumber_cstr = element->Attribute("partnumber");
    if (partnumber_cstr != nullptr) {
        LOG_DEBUG(false, "Object id " << id << " has the partnumber " << partnumber_cstr << ".");
    }
    const char* name_cstr = element->Attribute("name");
    if (name_cstr != nullptr) {
        std::string name(name_cstr);
        if (!name.empty()) {
            LOG_DEBUG(false, "Object id " << id << " has the name " << name << ".");
        }
    }

    // XXXXXX
    if (!this->geoOnly) {
        const char* pid_cstr = element->Attribute("pid");
        int pid = -1;
        if (pid_cstr != nullptr) {
            try {
                pid = std::stoi(pid_cstr);
            } catch (const std::exception& e) {
                std::cerr << "Error: The pid is not a valid integer." << std::endl;
                return ErrorCode::BAD_3MF;
            }
        }
        objectDict[id]->defaultColorGroup = pid; // faultColorGroup will be -1 if there was no pid
        LOG_DEBUG(this->debug, "Object id " << id << " has pid " << pid << ".");
        const char* pindex_cstr = element->Attribute("pindex");
        int pindex = -1;
        if (pindex_cstr != nullptr) {
            try {
                pindex = std::stoi(pindex_cstr);
            } catch (const std::exception& e) {
                std::cerr << "Error: The pindex is not a valid integer." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            if (pindex != -1 && pid == -1) {
                std::cerr << "Error: Object " << std::to_string(id) << " has no default color or texture group but has an index into one. This is an error." << std::endl;
                return ErrorCode::BAD_3MF;
            }
        }
        
        LOG_DEBUG(this->debug, "Object id " << id << " has pindex " << pindex << ".");
        objectDict[id]->defaultPindex = pindex;

        PixelColor defaultColor = DEFAULT_COLOR; // This also covers the case where pid == -1
        auto itc = colorDict.find(pid);
        auto itb = basematDict.find(pid);
        auto itt = texture2dgroupDict.find(pid);
        auto itm = multiDict.find(pid);

        if (itc != colorDict.end()) {
            // std::vector<std::string> colorArray = itc->second; XXX Don't need?
            PixelColor color = itc->second[pindex];
            LOG_DEBUG(this->debug, "We got color " << color << " in colorDict");
            defaultColor = color;
        } else if (itb != basematDict.end()) {
            PixelColor displayColor = itb->second[pindex];
            defaultColor = displayColor;
            LOG_DEBUG(this->debug, "We got displayColor " << displayColor << " in basematDict");
        } else if (itt != texture2dgroupDict.end()) {
            //XXXXX
            PixelColor returnColor;
            if (colorFromTexture(itt->second, pindex, returnColor) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Could not get color from texture pixel" << std::endl;
                return ErrorCode::OTHER;
            }
            defaultColor = returnColor;
            LOG_DEBUG(this->debug, "Received default color of: " << defaultColor);
        } else if (itm != multiDict.end()) {
            LOG_DEBUG(this->debug, "Got multi item with key " << itm->first << " and value " << itm->second);
            PixelColor returnColor;
            if (colorFromMulti(itm->second, pindex, returnColor) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Could not get color from texture pixel" << std::endl;
                return ErrorCode::OTHER;
            }
            defaultColor = returnColor;
            LOG_DEBUG(this->debug, "Set default color to #ffffff");
        }

        // I have to call harden() here. Simple assignment is just a pointer and what it points to goes away.
        // This way it is allocated on the heap and stays until cleaned up in clearData().
        objectDict[id]->defaultColor = defaultColor;
    }
    // XXXXXXXX

    // Now handle child elements of the object
    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); 
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); 
        
        if (tag_name == "mesh") {
            if (objectDict[id]->objGdpHandle.isValid()) {
                LOG_DEBUG(false, "We've already built object id " << id);
                descendant = descendant->NextSiblingElement();
                continue;
            }

            GU_Detail* new_gdp = new GU_Detail();
            objectDict[id]->objGdpHandle.allocateAndSet(new_gdp, true);
            GU_Detail* objGdp = objectDict[id]->objGdpHandle.gdpNC();
            // A new detail can have the address of one freed earlier, so the base material and layer attributes
            // are looked up afresh for it
            this->baseAttrGdp = nullptr;
            this->layerAttrGdp = nullptr;

            LOG_DEBUG(false, "Added objGdp for object id " << id);

            // Volumetric Extension: volume data (color, materials, properties) attached to the mesh, read once the
            // mesh is built
            int meshVolumeDataId = 0;
            for (const tinyxml2::XMLAttribute *attr = descendant->FirstAttribute(); attr; attr = attr->Next()) {
                if (strcmp(localName(attr->Name()), "volumeid") == 0) {
                    meshVolumeDataId = attr->IntValue();
                }
            }


            int numVertices = 0;
            int numTriangles = 0;
            if (handleMesh(descendant, numVertices, numTriangles, id) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Unable to handle mesh object." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            LOG_DEBUG(false, "For the mesh of object " << id << " we have "
                << numVertices << " points and " << numTriangles << " triangles.");

	    if (meshVolumeDataId > 0) {
		UT_BoundingBox meshBox;
		objGdp->getBBox(&meshBox);
		if (meshBox.isValid() && addVolumeData(id, meshVolumeDataId, meshBox) != ErrorCode::SUCCESS) {
		    return ErrorCode::BAD_3MF; // addVolumeData() has put an error on the node
		}
	    }

	    // Tag every primitive in this object with the 3mf object it came from,
	    // so the information survives merging multiple objects into one gdp.
	    // object_id is unique across the whole import. An object from a referenced model file was given a new id
	    // (see renumberResourceIds()), so model_file and file_object_id say which file it came from and the id it
	    // has there. For an object in the root model file, file_object_id is the same as object_id.
	    GA_RWHandleI objectIdHandle(objGdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "object_id", 1));
	    GA_RWHandleS meshNameHandle(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "mesh_name", 1));
	    GA_RWHandleS modelFileHandle(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "model_file", 1));
	    GA_RWHandleI fileObjectIdHandle(objGdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "file_object_id", 1));
	    std::string thisMeshName = (name_cstr != nullptr) ? std::string(name_cstr) : std::string("");
	    int fileObjectId = id;
	    element->QueryIntAttribute("read3mf_fileid", &fileObjectId);
	    UT_StringHolder thisModelFile(this->currentModelPart);
	    for (GA_Iterator it(objGdp->getPrimitiveRange()); !it.atEnd(); ++it) {
    		objectIdHandle.set(*it, id);
    		meshNameHandle.set(*it, thisMeshName);
    		modelFileHandle.set(*it, thisModelFile);
    		fileObjectIdHandle.set(*it, fileObjectId);
	    }

        } else if (strcmp(localName(tag_name_cstr), "levelset") == 0) {
            // Volumetric Extension: the object's shape is a level set instead of a mesh
            if (objectDict[id]->objGdpHandle.isValid()) {
                LOG_DEBUG(false, "We've already built object id " << id);
                descendant = descendant->NextSiblingElement();
                continue;
            }
            GU_Detail* new_gdp = new GU_Detail();
            objectDict[id]->objGdpHandle.allocateAndSet(new_gdp, true);
            if (handleLevelSet(descendant, id) != ErrorCode::SUCCESS) {
                return ErrorCode::BAD_3MF; // handleLevelSet() has put an error on the node
            }
            // The same attributes as a mesh object's primitives
            LOG_DEBUG(this->debug, "Tagging the level set of object " << id);
            GU_Detail* objGdp = objectDict[id]->objGdpHandle.gdpNC();
            GA_RWHandleI objectIdHandle(objGdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "object_id", 1));
            GA_RWHandleS meshNameHandle(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "mesh_name", 1));
            GA_RWHandleS modelFileHandle(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "model_file", 1));
            GA_RWHandleI fileObjectIdHandle(objGdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "file_object_id", 1));
            int fileObjectId = id;
            element->QueryIntAttribute("read3mf_fileid", &fileObjectId);
            const UT_StringHolder thisMeshName((name_cstr != nullptr) ? name_cstr : "");
            const UT_StringHolder thisModelFile(this->currentModelPart);
            for (GA_Iterator it(objGdp->getPrimitiveRange()); !it.atEnd(); ++it) {
                objectIdHandle.set(*it, id);
                meshNameHandle.set(*it, thisMeshName);
                modelFileHandle.set(*it, thisModelFile);
                fileObjectIdHandle.set(*it, fileObjectId);
            }
        } else if (tag_name == "metadatagroup") {
            std::cerr << "Warning: We do not yet handle metadatagroups, so results might be suspect." << std::endl;
        } else if (tag_name == "components") {
            if (!objectDict[id]->objGdpHandle.isValid()) {
                GU_Detail* new_gdp = new GU_Detail();
                objectDict[id]->objGdpHandle.allocateAndSet(new_gdp, true);
                GU_Detail* objGdp = objectDict[id]->objGdpHandle.gdpNC();

                LOG_DEBUG(false, "Added objGdp for object id " << id);
            }
            if (handleComponents(descendant, id) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Could not parse components of an object." << std::endl;
                return ErrorCode::OTHER;
            }
        } else {
            std::cerr << "Warning: Ignoring unrecognized tag name " << tag_name << ", so results might be suspect." << std::endl;
        }

        descendant = descendant->NextSiblingElement();
    }
    LOG_DEBUG(this->debug, "Exiting handleObject");

    return ErrorCode::SUCCESS;
}


//
// Parse a mesh part of the tree and set up Houdini datastructures.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleMesh(XMLElement* element, int& numVertices, int& numTriangles, const int objID) {
    LOG_DEBUG(this->debug, "Entering handleMesh");

    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        LOG_DEBUG(false, "Got tagname " << tag_name);
        if (tag_name == "vertices") {
            if (handleVertices(descendant, numVertices, objID) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Unable to handle a vertex for object ID " << objID << "." << std::endl;
                return ErrorCode::BAD_3MF;
            }
        } else if (tag_name == "triangles") {
            if (handleTriangles(descendant, numTriangles, objID) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Unable to handle a triangle for object ID " << objID << "." << std::endl;
                return ErrorCode::BAD_3MF;
            }
        }
        descendant = descendant->NextSiblingElement();
    }

    /*
    # If we've used color on some faces and texture on others, then we need
    # to make sure the color that Houdini will create on the textured faces
    # is white so we don't interfere with the texture.
    // Add this XXX
    shop_attrib = geo.findPrimAttrib("shop_materialpath")
    color_attrib = geo.findVertexAttrib("Cd")
    if shop_attrib is not None and color_attrib is not None:
        for prim in geo.prims():
            #get texture attrib
            value = prim.stringAttribValue(shop_attrib)
            if value != "":
                for v in prim.vertices():
                    recolor_attrib = geo.findVertexAttrib("recolor")
                    if recolor_attrib is not None:
                        v.setAttribValue(color_attrib, WHITE_ARRAY)
                
    */
    LOG_DEBUG(this->debug, "Exiting handleMesh");

    return ErrorCode::SUCCESS;
}


//
// Parse the components section of an object.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleComponents(XMLElement* element, int parentID) {
    LOG_DEBUG(this->debug, "Entering handleComponents");

    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        if (tag_name == "component") {
            if (handleComponent(descendant, parentID) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Failed to handle a component of an object." << std::endl;
                return ErrorCode::BAD_3MF;
            } 
        } else {
                std::cerr << "Error: A object components section contained a tag other than a component." << std::endl;
                return ErrorCode::BAD_3MF;
        }
        descendant = descendant->NextSiblingElement();
    }

    LOG_DEBUG(this->debug, "Exiting handleComponents");

    return ErrorCode::SUCCESS;
}


//
// Parse an object that consists of other components, which are objects. This can be recursive.
// A component whose object is in another model file was pointed at that object's new id when the file was read
// (see processReferencedModels()), so it's handled like any other.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleComponent(XMLElement* element, int parentID) {
    LOG_DEBUG(this->debug, "Entering handleComponent");

    const char* id_cstr = element->Attribute("objectid");
    if (id_cstr == nullptr) {
        std::cerr << "Error: A component has no object id." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    int id = -1;
    try {
        id = std::stoi(id_cstr);
    } catch (const std::exception& e) {
        std::cerr << "Error: Failed to convert an object id to an integer." << std::endl;
        return ErrorCode::BAD_3MF;
    }
    LOG_DEBUG(false, "We got component object id " << id);
    this->componentIds.insert(id); // So, without build instructions, it isn't placed a second time on its own

    // We only read the root model file. If the component's object is in another one, say so instead of
    // looking for that object id among the root file's objects, where it either isn't or is a different one.
    std::string otherFile;
    if (refersToOtherModelFile(element, this->rootModelPart, otherFile)) {
        std::string msg = "A component refers to object " + std::to_string(id) + " in the model file '" + otherFile
            + "', which wasn't read. This shouldn't happen; please report it with the file.";
        std::cerr << "Error: " << msg << std::endl;
        this->addError(SOP_MESSAGE, msg.c_str());
        return ErrorCode::BAD_3MF;
    }
    const char *xform_cstr = element->Attribute("transform");
    if (xform_cstr == nullptr) {
        LOG_DEBUG(false, "with no xform");
    }

    // Merge object with id into parentID's gdp applying the transform we found

    // Look up the ID once
    auto it = objectDict.find(id);
    // Check if it exists in the map.
    if (it == objectDict.end()) {
        std::cerr << "Error: Component object " << id << " has not already been built." << std::endl;
        return ErrorCode::OTHER;
    }
    // Check if the handle actually contains geometry.
    if (it->second->objGdpHandle.isNull()) {
        std::cerr << "Error: Component object " << id << " has not yet been given a GU_Detail." << std::endl;
        return ErrorCode::OTHER;
    }
    auto itp = objectDict.find(parentID);
    // Check if it exists in the map.
    if (itp == objectDict.end()) {
        std::cerr << "Error: We encountered a parent of a component object that has not already been entered." << std::endl;
        return ErrorCode::OTHER;
    }
    // Check if the handle actually contains geometry.
    if (itp->second->objGdpHandle.isNull()) {
        std::cerr << "Error: We encountered a component object whose parent has not yet been given a GU_Detail.." << std::endl;
        return ErrorCode::OTHER;
    }

    // Get component object's transform
    UT_Matrix4 transform;
    if (!xform_cstr) {
        transform.identity();
    } else if (!parseTransformString(xform_cstr, transform)) {
        std::cerr << "Error: Could not parse transform string for a component." << std::endl;
        return ErrorCode::BAD_3MF;
    }

    // Read Instances as Packed Primitives: remember the component, rather than copying its geometry into the parent. The
    // parent becomes a packed primitive holding one packed primitive per component (see packedContentsFor()).
    if (this->packInstances) {
        itp->second->components.push_back({id, transform});
        LOG_DEBUG(false, "Recorded component " << id << " of object " << parentID);
        return ErrorCode::SUCCESS;
    }

    // Use the .gdp() method from the header for read-only access
    const GU_Detail* sourceGdp = it->second->objGdpHandle.gdp();
    // Ensure this handle is the only one pointing to this geometry
    itp->second->objGdpHandle.makeUnique();
    GU_Detail* parentGdp = itp->second->objGdpHandle.gdpNC(); // Non-const, since we'll change it

    if (!sourceGdp || !parentGdp) {
        std::cerr << "Error: No geometry detail for an object or objects." << std::endl;
        return ErrorCode::OTHER;
    }
/*
    // Capture current point count before merge
    GA_Offset start_pt_off = parentGdp->getNumPoints();

    // Do the merge
    parentGdp->merge(*sourceGdp);

    // Capture new count
    GA_Offset end_pt_off = parentGdp->getNumPoints();

    // Create the range using the offsets
    GA_Range new_points(parentGdp->getPointMap(), start_pt_off, end_pt_off);
*/    
    // Capture current point and primitive offsets before merge
    GA_Offset start_pt_off = parentGdp->getNumPointOffsets();
    GA_Offset start_prim_off = parentGdp->getNumPrimitiveOffsets();
    // Do the merge
    parentGdp->merge(*sourceGdp);
    // Capture new offset
    GA_Offset end_pt_off = parentGdp->getNumPointOffsets();
    // Create the range using the offsets
    GA_Range new_points(parentGdp->getPointMap(), start_pt_off, end_pt_off);


    // The new primitives: a primitive with a transform of its own, such as a volume, has it transformed too.
    // (An empty GA_Range() here crashes once there's a volume.)
    GA_Range new_prims(parentGdp->getPrimitiveMap(), start_prim_off, parentGdp->getNumPrimitiveOffsets());

    // Transform the points and primitives
    parentGdp->transform(
        transform,              // The matrix
        new_prims,              // Argument 2: Our New Primitive Range
        new_points,             // Argument 3: Our New Point Range
        false                   // Argument 4: just_P (false means transform vectors too)
    );

    LOG_DEBUG(false, "Merge gdp from object " << id << " into parent of id " << parentID);

    LOG_DEBUG(this->debug, "Exiting handleComponent");

    return ErrorCode::SUCCESS;
}


//
// Process vertices in the mesh.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleVertices(XMLElement* element, int& numVertices, const int objID) {
    LOG_DEBUG(false, "Entering handleVertices");
    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        LOG_DEBUG(false, "     Got tagname "<< tag_name);
        if (tag_name == "vertex") {
            double xpos = 0.0, ypos = 0.0, zpos = 0.0;
            XMLError result_x = descendant->QueryDoubleAttribute("x", &xpos);
            XMLError result_y = descendant->QueryDoubleAttribute("y", &ypos);
            XMLError result_z = descendant->QueryDoubleAttribute("z", &zpos);

            if (result_x != XML_SUCCESS || result_y != XML_SUCCESS || result_z != XML_SUCCESS) {
                std::cerr << "Error: A coordinate for a vertex is missing or invalid." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            std::vector<float> pos;
            // Using static_cast to explicitly convert double (read from XML) to float
            pos.push_back(static_cast<float>(xpos));
            pos.push_back(static_cast<float>(ypos));
            pos.push_back(static_cast<float>(zpos));
            UT_Vector3 p_coord(xpos, ypos, zpos);
            
            this->vertexDict[numVertices] = pos;
            LOG_DEBUG(false, "    Got vertex pos " << xpos << ", " << ypos << ", " << zpos << " for vertex # "
                << numVertices);

            // We now create the actual points in handleTriangle()
            ++numVertices;
        } else {
            std::cerr << "We found a non-vertex tag " << tag_name << " in the vertex section of the mesh." << std::endl;
            return ErrorCode::BAD_3MF;
        }
        descendant = descendant->NextSiblingElement();
    }

    LOG_DEBUG(false, "Exiting handleVertices");

    return ErrorCode::SUCCESS;
}


//
// Process triangles in the mesh. We set up a bunch of the attribute handles here so we don't need to test and create
// them in handleTriangle() for each triangle. Currently I end up with these attributes always, even if this part
// doesn't need them (like texture, for instance). I need to figure out how to avoid that, but that's a next step. XXX
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleTriangles(XMLElement* element, int& numTriangles, const int objID) {
    LOG_DEBUG(this->debug, "Entering handleTriangles");
    
    auto ito = objectDict.find(objID);
    if (ito == objectDict.end() || !ito->second->objGdpHandle.isValid()) {
        std::cerr << "Error: Missing necessary information for an object." << std::endl;
        return ErrorCode::OTHER;
    }
    // Check if the handle actually contains geometry.
    if (ito->second->objGdpHandle.isNull()) {
        std::cerr << "Error: Missing a GU_Detail for object." << std::endl;
        return ErrorCode::OTHER;
    }
    GU_Detail* objGdp = ito->second->objGdpHandle.gdpNC(); // non-const since we'll be changing it
    LOG_DEBUG(this->debug, "We currently have " << objGdp->getNumPoints() << " points, "
        << objGdp->getNumVertices() << " vertices, and " << objGdp->getNumPrimitives() << " prims");


    // By default we give a -1 object id. Primitives in objects with ids in the build items will
    // have a proper positive object id. The ones that aren't there will be left with the default.
    // (All primitives will have an object id attribute if any of them do.)
    GA_RWHandleID obj_h = GA_RWHandleID(objGdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "object_id", 1, GA_Defaults(-1)));
    if (!obj_h.isValid()) {
        addError(SOP_MESSAGE, "object_id attribute handle is invalid after its creation.");
        std::cerr << "Error: object_id attribute handle is invalid for object " << objID << " after its creation." << std::endl;
        return ErrorCode::OTHER;
    }

    // XXX Check somehow if we're *really* using color/texture/whatever on the triangles. Alas, that check happens for real
    // in handleTriangle(), but it's expensive to do all this for every triangle, so we do it here.
    // When this was in handleTriangle() I tested if we'd already created it by trying to find an existing vertex color attribute
    // Does this guarantee it's a color attribute?? XXX
    //GA_RWHandleV3 Cd_h(objGdp->findDiffuseAttribute(GA_ATTRIB_VERTEX));
    // XXXXXX
    // These are safely invalid when declared this way. Is it okay to do this once per object as we are? Or should I
    // keep them across objects? Will this mess up objects that already have had attributes applied? XXXXX
    GA_RWHandleV3 Cd_h;
    GA_RWHandleF alpha_h;
    GA_RWHandleV2 UV_h;
    GA_RWHandleS texture_h;
    GA_RWHandleS material_h;
    GA_RWHandleS override_h;

    if (!this->geoOnly) {
        if (this->hasColor || this->hasTexture || this->hasBase || this->hasMulti || this->hasComp) { // XXXXX
            Cd_h = GA_RWHandleV3(objGdp->addFloatTuple(GA_ATTRIB_VERTEX, "Cd", 3, GA_Defaults(1.0)));
            Cd_h->setTypeInfo(GA_TYPE_COLOR);
            if (!Cd_h.isValid()) {
                addError(SOP_MESSAGE, "Color attribute handle is invalid after its creation.");
                std::cerr << "Error: Color attribute handle is invalid after its creation for object " << objID << std::endl;
                return ErrorCode::OTHER;
            }
            alpha_h = GA_RWHandleF(objGdp->addFloatTuple(GA_ATTRIB_VERTEX, "alpha", 1, GA_Defaults(1.0)));
            if (!alpha_h.isValid()) {
                addError(SOP_MESSAGE, "Alpha attribute handle is invalid after its creation.");
                std::cerr << "Error: Alpha attribute handle is invalid after its creation for object " << objID << std::endl;
                return ErrorCode::OTHER;
            }
        }

        if (this->hasTexture || this->hasMulti) { // XXXXXX
            // I should be able to use GEO_STD_ATTRIB_TEXTURE in place of "uv", but it seems I can't
            UV_h = GA_RWHandleV2(objGdp->addFloatTuple(GA_ATTRIB_VERTEX, "uv", 2, GA_Defaults(0.0)));
            if (!UV_h.isValid()) {
                addError(SOP_MESSAGE, "UV attribute handle is invalid after its creation.");
                std::cerr << "Error: UV attribute handle is invalid for object " << objID << " after its creation." << std::endl;
                return ErrorCode::OTHER;
            }
            UV_h->setTypeInfo(GA_TYPE_TEXTURE_COORD);

            // I should be able to use GEO_STD_ATTRIB_MATERIAL in place of "shop_materialpath", but it seems I can't
            //GA_RWHandleS material_h = GA_RWHandleS(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "shop_materialpath", 1));
            material_h = GA_RWHandleS(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "shop_materialpath", 1));
            if (!material_h.isValid()) {
                addError(SOP_MESSAGE, "material path attribute handle is invalid after its creation.");
                std::cerr << "Error: material path attribute handle is invalid for object " << objID << " after its creation." << std::endl;
                return ErrorCode::OTHER;
            }

            // XXX For strings Houdini has to do a lookup to see if the string already exists so it can use the right index
            // for the string in the attribute. So maybe I should do this once for all the primitives in the new range
            // once I leave handleTriangle() XXX
            // Create an attribute to store the specific texture path for each primitive
            if (this->overrideShader) {
                override_h = GA_RWHandleS(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "material_override", 1));
                if (!override_h.isValid()) {
                    addError(SOP_MESSAGE, "override attribute handle is invalid after its creation.");
                    std::cerr << "Error: override attribute handle is invalid for object " << objID << " after its creation." << std::endl;
                    return ErrorCode::OTHER;
                }
            } else {
                override_h = nullptr;
            }
        } // XXXXX
    }
    // XXXXXXXX

    UT_Map<PointKey, GA_Offset> localPointDict;

    tinyxml2::XMLElement* descendant = element->FirstChildElement();
    LOG_DEBUG(false, "got next descendent element");
    while (descendant != nullptr) {
        const char* tag_name_cstr = descendant->Name(); // plain tag name
        std::string tag_name(tag_name_cstr ? tag_name_cstr : ""); // Safely get tag name
        LOG_DEBUG(false, "     Got tagname " << tag_name);
        if (tag_name == "triangle") {
            if (handleTriangle(descendant, numTriangles, objID, objGdp, localPointDict, obj_h, Cd_h, alpha_h, UV_h,
                material_h, override_h) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Unable to handle a triangle for object ID " << objID << "." << std::endl;
                return ErrorCode::BAD_3MF;
            }
            ++numTriangles;
        } else {
            std::cerr << "We found a non-triangle tag " << tag_name << " in the triangle section of the mesh." << std::endl;
            return ErrorCode::BAD_3MF;
        }
        descendant = descendant->NextSiblingElement();
    }
    
    /* // For debugging / testing
    if (this->debug && !objGdp->checkValidTopology()) {
        LOG_DEBUG(true, "Error: Topology is invalid after building primitives.");
        return ErrorCode::OTHER;
    }
    */

    LOG_DEBUG(this->debug, "We now have " << objGdp->getNumPoints() << " points, "
        << objGdp->getNumVertices() << " vertices, and " << objGdp->getNumPrimitives() << " prims");

    LOG_DEBUG(this->debug, "Exiting handleTriangles");

    return ErrorCode::SUCCESS;
}


//
// Add a primitive to the mesh. This is where all the interesting stuff happens.
// The pid of the triangle points to a colorgroup/basematerials/texture2dgroup/multiproperties
// The pindices (p1, p2, p3) have further indexing info for each vertex of the triangle
// and the meaning of those pindices changes depending on whether it's a color, texture,
// or multiproperty we're handling.
// Coming into this, the object has already been assigned a default color, based either on
// an entry in a color group or a coordinate in an entry in a texture group. If there wasn't
// one of those, it has been assigned a global default color and its defaultColorGroup will
// be -1. We also know that the attribute handles passed as parameters have been created and are valid.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleTriangle(XMLElement* element, int& numTriangles, const int objID, GU_Detail* objGdp,
    UT_Map<PointKey, GA_Offset>& pointDict, GA_RWHandleID& obj_h, GA_RWHandleV3& Cd_h, GA_RWHandleF& alpha_h,
    GA_RWHandleV2& UV_h, GA_RWHandleS& material_h, GA_RWHandleS& override_h) {

    LOG_DEBUG(this->debug, "Entering handleTriangle");
    LOG_DEBUG(false, "We currently have " << objGdp->getNumPoints() << " points, "
        << objGdp->getNumVertices() << " vertices, and " << objGdp->getNumPrimitives() << " prims");

    // For each vertex on the triangle, set up its index into the list of vertices in the 3mf file.
    // This can be confusing, since the 3mf format numbers the vertices from 1 rather than 0.
    // These are indices into the list of vertices rather than being the vertex info themselves.
    UT_FixedArray<int, 3> verts;
    verts[0] = -1;
    verts[1] = -1;
    verts[2] = -1;

    // Use QueryIntAttribute to check for existence and safe conversion simultaneously. We are gathering
    // for each vertex its index into the 3mf file's list of vertices for this object.
    tinyxml2::XMLError result_v1 = element->QueryIntAttribute("v1", &verts[0]);
    tinyxml2::XMLError result_v2 = element->QueryIntAttribute("v2", &verts[1]);
    tinyxml2::XMLError result_v3 = element->QueryIntAttribute("v3", &verts[2]);

    // Check if any of the three required attributes for the indices of the points/vertices are missing/invalid
    if (result_v1 != tinyxml2::XML_SUCCESS || result_v2 != tinyxml2::XML_SUCCESS || result_v3 != tinyxml2::XML_SUCCESS) {
        std::cerr << "Error: A triangle is missing a required vertex index (v1, v2, or v3) or the index is invalid."
            << std::endl;
        return ErrorCode::BAD_3MF;
    }

    // Take into account which way we are winding around the triangle.
    if (this->flip) {
        int buffer;
        buffer = verts[0];
        verts[0] = verts[2];
        verts[2] = buffer;
    }

    LOG_DEBUG(false, "    We have v1: " << verts[0] << " v2: " << verts[1] << " v3: " << verts[2]);

    // Now that we have the indices for the vertices/points, use those indices to get their coordinates and add those
    // to vertexDict. (They are called vertices in 3mf but points in Houdini.)
    UT_FixedArray<UT_Vector3, 3> posList;
    for (exint i = 0; i < 3; ++i) {
        // Correct use of .find() to avoid "Auto-Insertion" of empty entries
        auto it = vertexDict.find(verts[i]);

        // Safety Check: Verify the vertex ID actually exists in the dictionary
        if (it == vertexDict.end()) {
            std::cerr << "Error: Triangle refers to vertex ID " << verts[i] 
                      << " which was never defined in the mesh." << std::endl;
            return ErrorCode::BAD_3MF;
        }

        // Get reference to the vector stored in the map iterator (it->second)
        const std::vector<float>& vert_coords = it->second;

        // Critical Size Check: Prevent out-of-bounds access on vert_coords[2]
        if (vert_coords.size() < 3) {
            std::cerr << "Error: Vertex ID " << verts[i] 
                      << " has only " << vert_coords.size() 
                      << " coordinates (3 expected)." << std::endl;
            return ErrorCode::OTHER;
        }

        // Safe Assignment: We now know indices 0, 1, and 2 exist
        posList[i].assign(vert_coords[0], vert_coords[1], vert_coords[2]);

        LOG_DEBUG(false, "Vertex " << i << " (ID:" << verts[i] << ") pos: " << vert_coords[0] << ", "
            << vert_coords[1] << ", " << vert_coords[2]);
    }
   
    // Note that if there's already a point of the same position on this object, we reuse it,
    // since we'd otherwise get a coincident point for every vertex at this point. If there's
    // no point yet in that position for this object, create one.
    PointKey lookupKey;
    LOG_DEBUG(false, "Detail currently has " << objGdp->getNumVertices() << " vertices.");
    // Manually append vertices and wire them to points
    GA_Offset p_offsets[3];
    for (exint i = 0; i < 3; i++) { // cycle through vertices
        lookupKey.pos = posList[i];
        auto itp = pointDict.find(lookupKey);
        if (itp != pointDict.end()) { // We already have this point
            p_offsets[i] = itp->second;
            LOG_DEBUG(false, "    We already have point " << p_offsets[i]);
        } else { // We haven't seen this point yet in this copy of the object
            // New point. Add it to the dictionary and set the vertex to it and set its position.
            p_offsets[i] = objGdp->appendPoint();
            LOG_DEBUG(false, "Got p_offset " << p_offsets[i] << " for new point.");
            objGdp->setPos3(p_offsets[i], posList[i]);
            pointDict[lookupKey] = p_offsets[i];
        }
        //poly->appendVertex(p_offset);
        //poly->setPointOffset(i, p_offset);

        LOG_DEBUG(false, "Added vertex.");
    }

    // Create the polygon
    //GU_PrimPoly *poly = GU_PrimPoly::build(objGdp, 3, p_offsets, false);
    GU_PrimPoly *poly = (GU_PrimPoly *)objGdp->appendPrimitive(GA_PRIMPOLY);
    poly->appendVertex(p_offsets[0]);
    poly->appendVertex(p_offsets[1]);
    poly->appendVertex(p_offsets[2]);

    // Mark it as closed (required for a face)
    poly->close();
    GA_Offset primOff = poly->getMapOffset();

    /* // For testing/debuging
    if (this->debug && primOff % 10 == 0) {
        // validate() checks the internal topology and attribute pages
        if (!objGdp->checkValidTopology()) {
            LOG_DEBUG(true, "CRITICAL: Geometry corrupted at triangle index: " << primOff);
            // If it's corrupt, stop immediately so you can inspect the previous log entries
            return ErrorCode::OTHER; 
        }
    }
    */
    LOG_DEBUG(this->debug, "After bulding poly, we have " << objGdp->getNumPoints() << " points, "
        << objGdp->getNumVertices() << " vertices, and " << objGdp->getNumPrimitives() << " prims");
    obj_h.set(primOff, objID);
    LOG_DEBUG(this->debug, "Got " << primOff << " for the prim offset.");
    LOG_DEBUG(this->debug, "Poly ptr is " << poly);

    // We are now done with the actual geometry

    
    //
    // Now Look for texture/color/etc. on the triangles.
    // In Houdini we use vertex color totally and don't try to optimize
    // by using point or prim or detail color. It is hard at this point
    // in the logic to tell if something else will use vertex color in the model, and all the other types can be built off
    // of vertex color in any case, although it might take up more attribute space.
    // Coming into this routine the object has been given a default color and default colorgroup or texturegroup id.
    //

    // First check if we have any color/texture. If not,we're done.
    if (this->geoOnly || (!this->hasColor && !this->hasTexture && !this->hasBase && !this->hasMulti && !this->hasComp)) {
        return ErrorCode::SUCCESS;
    }

    // The triangle's base material, if it has one, as primitive attributes
    if (!this->baseMaterialDict.empty()) {
        this->setBaseMaterialAttrs(element, objID, objGdp, primOff);
    }
    int pid = -1; // The pid on the triangle in the 3mf file, if it has one
    int groupID;  // The colorgroup, texture2dgroup, etc. the triangle uses: its pid, or else its object's default

    const ObjectData* object = this->objectDict[objID];
    if (element->QueryIntAttribute("pid", &pid) != tinyxml2::XML_SUCCESS) {
        groupID = object->defaultColorGroup; // No pid, so the object's default group (-1 if it has none)
    } else {
        groupID = pid;
    }
    LOG_DEBUG(false, "We have pid " << pid << " and groupID " << groupID);

    // The triangle's default color, in case it's needed
    PixelColor defaultColor = object->defaultColor;

    // What kind of group the triangle uses. These are looked up for each triangle: a hash lookup or two, which is
    // small next to parsing the triangle's XML. Work that's the same for every triangle of a texture group (its
    // opaque copy, its shaders) is done once, the first time the group is used (prepareTextureGroup()). The
    // pointers point into the dictionaries, whose entries stay put while triangles are read.
    bool useTexture = false;
    bool useMulti = false;
    bool useBase = false;
    const std::vector<PixelColor>* colorArray = nullptr;    // The colors of a color group
    const std::vector<UT_Vector2>* coordArray = nullptr;    // The uv coordinates of a texture group
    const std::vector<PixelColor>* basematArray = nullptr;  // The display colors of a base materials group
    TextureGroupData* textureData = nullptr;                // A texture group, for a plain (not multi) texture
    MultiData* multiData = nullptr;                         // A multiproperties group

    if (groupID != -1) {
        auto itt = this->texture2dgroupDict.find(groupID);
        if (itt != this->texture2dgroupDict.end()) {
            textureData = &itt->second;
            if (textureData->coords.empty()) {
                std::cerr << "Error: Array of uv coordinates for this texture group has size 0" << std::endl;
                return ErrorCode::OTHER;
            }
            if (this->prepareTextureGroup(groupID, *textureData) != ErrorCode::SUCCESS) {
                return ErrorCode::OTHER;
            }
            coordArray = &textureData->coords;
            useTexture = true;
        } else if (auto itc = this->colorDict.find(groupID); itc != this->colorDict.end()) {
            colorArray = &itc->second;
        } else if (auto itb = this->basematDict.find(groupID); itb != this->basematDict.end()) {
            basematArray = &itb->second;
            useBase = true;
        } else if (auto itm = this->multiDict.find(groupID); itm != this->multiDict.end()) {
            multiData = &itm->second;
            useMulti = true;
        } else {
            LOG_DEBUG(this->debug, "Warning: A triangle has an unknown property: " << groupID << " -- assigning default color");
            groupID = -1; // Just use the default color, below.
        }
    }

    // If we still haven't found a colorgroup/texture2dgroup or whatever, then force us to use color
    if (groupID == -1) {
        useTexture = false;
        useMulti = false;
        LOG_DEBUG(false, "Setting texture and multi to false, since we're using default object color");
    }

    // Grab / set the pindices that provide the decorative info for each vertex of the triangle
    int p1;
    int p2;
    int p3;

    tinyxml2::XMLError result_p1 = element->QueryIntAttribute("p1", &p1);
    if (result_p1 != tinyxml2::XML_SUCCESS) {
        p1 = -1;
    }
    tinyxml2::XMLError result_p2 = element->QueryIntAttribute("p2", &p2);
    tinyxml2::XMLError result_p3 = element->QueryIntAttribute("p3", &p3);
    if (result_p2 != tinyxml2::XML_SUCCESS || result_p3 != tinyxml2::XML_SUCCESS) {
        p2 = p3 = p1; // SPEC says: If p2 or p3 is unspecified then p1 is used for the entire triangle.
    }
    if (groupID == -1 && p1 != -1) { // Is this what I should do? Or let obj default override? But indices could be wrong for that XXX
        LOG_DEBUG(false, "Warning: A triangle has no ID signifying which color/texture/multi group to use, but it specified indices into an unknown group. Assigning default color.");
        p1 = p2 = p3 = -1; // Use default color from the object
    }
    if (p1 == -1 && p2 == -1 && p3 == -1) { // We have to use the object default color
        useTexture = false;
        useMulti = false;
        LOG_DEBUG(this->debug, "Setting texture and multi to false so we'll use color");
    }

    // We're done getting the pid and pindex information and know whether it's texture, multiproperty or color.
    // (It's color if neither useMulti and useTexture are true.) So now we actually set the attribute that
    // give Houdini the decorative information.

    //
    // ------------------------
    // Using color
    // ------------------------
    //
    if (!useTexture && !useMulti) { // We're using color
        LOG_DEBUG(this->debug, "We are doing color");
        if (setColorAttrs(objGdp, groupID, defaultColor, colorArray, false, useBase, basematArray, poly, p1, p2, p3, Cd_h, alpha_h)
            != ErrorCode::SUCCESS) {
            std::cerr << "Error: Unable to set color attributes on triangle " << " for object id " << objID << std::endl;
            return ErrorCode::OTHER;
        } else {
            LOG_DEBUG(this->debug, "Back from setColorAttrs.");
            LOG_DEBUG(this->debug, "Exiting handleTriangle");
            return ErrorCode::SUCCESS;
        }
    }

    //
    // ------------------------
    // Using multiproperty
    // ------------------------
    //
    // Multi-properties for individual triangles. (We calculate the default color from a multiproperty elsewhere.)
    // Here we choose the multiproperty to use via the groupID (pid) and pick out the entry in that multiproperty
    // to use via the pindex. That line tells us what to do per layer. We cycle through those layers. If it's a color
    // we use it to set the basecolor on that layer's shader via that layer's shader's color attributes. Likewise
    // if it's a basematerial. If it's a texture we use the uvcoords for the texture entry as the uv attributes for
    // that layer's texture shader.
    //
    if (useMulti) {
        LOG_DEBUG(this->debug, "It's multi");
        if (!multiData) {
            std::cerr << "Error: Required multiproperty group is missing" << std::endl;
            return ErrorCode::OTHER;
        }
        const std::vector<int>& multiPids = multiData->multiPids;
        const std::vector<MultiType>& multiTypes = multiData->multiTypes;
        const std::vector<std::vector<int>>& multiPindices = multiData->multiPindices;

        // Each corner's pindex picks an entry (an <m:multi>) of the group
        const int entries = static_cast<int>(multiPindices.size());
        if (p1 < 0 || p1 >= entries || p2 < 0 || p2 >= entries || p3 < 0 || p3 >= entries) {
            std::string msg = "A triangle of object " + std::to_string(objID) + " uses entries "
                + std::to_string(p1) + ", " + std::to_string(p2) + " and " + std::to_string(p3)
                + " of multiproperties group " + std::to_string(groupID) + ", which has "
                + std::to_string(entries) + " entries, so the file is invalid.";
            std::cerr << "Error: " << msg << std::endl;
            this->addError(SOP_MESSAGE, msg.c_str());
            return ErrorCode::BAD_3MF;
        }

        // The stack as attributes, which hold the file's content (the group's shaders only show it): layers names
        // the kinds of the layers above any base material, bottom to top, and for layer k, layer<k>_Cd and
        // layer<k>_alpha give a color layer's color and alpha, layer<k>_uv and layer<k>_texture a texture layer's
        // uvs and image. A base material first is in base_material and base_displaycolor (setBaseMaterialAttrs(),
        // above). Save3mf writes the stack back from these.
        this->bindLayerAttrs(objGdp);
        if (!this->layers_h.isValid()) {
            std::cerr << "Error: The layers attribute couldn't be made for object id " << objID << std::endl;
            return ErrorCode::OTHER;
        }
        this->layers_h.set(primOff, multiData->layersText);

        for (size_t i = 0; i < multiPids.size(); ++i) {
            LOG_DEBUG(this->debug, "Multi cycle " << i);
            const int k = static_cast<int>(i) - multiData->baseLayers;
            // This layer's index at each corner: into its colorgroup, or into its texture2dgroup's coordinates
            const int c1 = multiPindices[p1][i];
            const int c2 = multiPindices[p2][i];
            const int c3 = multiPindices[p3][i];
            if (multiTypes[i] == MultiType::COLOR) {
                LayerAttrs* attrs = this->layerAttrsFor(k, MultiType::COLOR);
                if (attrs == nullptr) {
                    std::cerr << "Error: The color attributes of layer " << k << " couldn't be made" << std::endl;
                    return ErrorCode::OTHER;
                }
                auto itc = this->colorDict.find(multiPids[i]);
                if (itc == this->colorDict.end()) {
                    std::cerr << "Error: A multiproperty color layer's colorgroup is missing" << std::endl;
                    return ErrorCode::OTHER;
                }
                // The colors as the file has them, alpha included (a first layer's alpha is ignored when blending,
                // but it's still the file's value)
                if (setColorAttrs(objGdp, groupID, defaultColor, &itc->second, false, false, nullptr, poly, c1, c2, c3,
                    attrs->Cd_h, attrs->alpha_h) != ErrorCode::SUCCESS) {
                    std::cerr << "Error: Unable to set multi color attributes on triangle " << " for object id " << objID << std::endl;
                    return ErrorCode::OTHER;
                }
            } else if (multiTypes[i] == MultiType::BASE) {
                // The base material: base_material and base_displaycolor, already set. Its shader reads the latter.
            } else if (multiTypes[i] == MultiType::TEXTURE) {
                LayerAttrs* attrs = this->layerAttrsFor(k, MultiType::TEXTURE);
                if (attrs == nullptr) {
                    std::cerr << "Error: The texture attributes of layer " << k << " couldn't be made" << std::endl;
                    return ErrorCode::OTHER;
                }
                auto itLayer = this->texture2dgroupDict.find(multiPids[i]);
                if (itLayer == this->texture2dgroupDict.end()) {
                    std::cerr << "Error: A multiproperty texture layer's texture group is missing" << std::endl;
                    return ErrorCode::OTHER;
                }
                if (setTextureAttrs(objGdp, groupID, &itLayer->second.coords, poly, c1, c2, c3, attrs->uv_h)
                    != ErrorCode::SUCCESS) {
                    std::cerr << "Error: Unable to set multi texture attributes on triangle " << " for object id " << objID << std::endl;
                    return ErrorCode::OTHER;
                }
                attrs->texture_h.set(primOff, multiData->layerTextures[i]);
            } else {
                std::string msg = unsupportedLayerMessage(this->compositeIds, groupID, multiPids[i]);
                std::cerr << "Error: " << msg << std::endl;
                this->addError(SOP_MESSAGE, msg.c_str());
                return ErrorCode::OTHER;
            }
        }
        // preview_uv: where the viewport preview's image covers more than one tile of the top texture layer's
        // coordinates (makeMultiPreview()), those coordinates rescaled to it. Preview data, like Cd.
        if (multiData->previewUV) {
            LayerAttrs* topAttrs = this->layerAttrsFor(multiData->previewLayer, MultiType::TEXTURE);
            if (!this->previewUV_h.isValid()) {
                GA_Attribute* previewUV = objGdp->addFloatTuple(GA_ATTRIB_VERTEX, "preview_uv", 2, GA_Defaults(0.0));
                if (previewUV != nullptr) {
                    previewUV->setTypeInfo(GA_TYPE_TEXTURE_COORD);
                    this->previewUV_h.bind(previewUV);
                }
            }
            if (topAttrs != nullptr && topAttrs->uv_h.isValid() && this->previewUV_h.isValid()) {
                for (GA_Size j = 0; j < poly->getVertexCount(); ++j) {
                    const GA_Offset vtxOff = poly->getVertexOffset(j);
                    const UT_Vector2 uv = topAttrs->uv_h.get(vtxOff);
                    this->previewUV_h.set(vtxOff, UT_Vector2(
                        (uv[0] - multiData->previewMin[0]) / multiData->previewExtent[0],
                        (uv[1] - multiData->previewMin[1]) / multiData->previewExtent[1]));
                }
            }
        }

        // Cd: the layers blended, as the shaders show them, at each corner, so the triangle's color is in Cd as it
        // is for a plain colorgroup, and Save3mf writes it back. (Over a base material, a fully opaque color is
        // that color.) Not where a layer is a texture: one color per corner would lose its detail, and the texture
        // comes back through its own layer attributes.
        if (std::find(multiTypes.begin(), multiTypes.end(), MultiType::TEXTURE) == multiTypes.end()) {
            std::vector<PixelColor> blended(3);
            const int corners[3] = {p1, p2, p3};
            bool ok = true;
            for (int k = 0; k < 3 && ok; ++k) {
                ok = colorFromMulti(*multiData, corners[k], blended[k]) == ErrorCode::SUCCESS;
            }
            if (ok && setColorAttrs(objGdp, groupID, defaultColor, &blended, true, false, nullptr, poly, 0, 1, 2,
                                    Cd_h, alpha_h) != ErrorCode::SUCCESS) {
                std::cerr << "Error: Unable to set the blended color on a triangle for object id " << objID << std::endl;
                return ErrorCode::OTHER;
            }
        }
        // Set the shader to use
        if (material_h.isValid()) {
            material_h.set(primOff, multiData->lastShader);
        }
        LOG_DEBUG(this->debug, "Setting materialpath to " << multiData->lastShader);

        LOG_DEBUG(this->debug, "Exiting handleTriangle");
        return ErrorCode::SUCCESS;
    }

    //
    // ------------------------
    // Using texture
    // ------------------------
    //
    LOG_DEBUG(this->debug, "Entering texture section we have p1 "<< p1 << ", p2 " << p2 << ", p3 " << p3
        << " and default color " << defaultColor);

    // coordArray contains the uvs
    if (!coordArray || !textureData) {
        std::cerr << "Error: Our array of uv coordinates is null but mustn't be, since we have a texture." << std::endl;
        return ErrorCode::OTHER;
    }

    // prepareTextureGroup() has already made the opaque texture, since this is a regular texture and not a
    // multiproperty texture
    if (setTextureAttrs(objGdp, groupID, coordArray, poly, p1, p2, p3, UV_h) != ErrorCode::SUCCESS) {
        std::cerr << "Error: Unable to set multi texture attributes on triangle " << " for object id " << objID << std::endl;
        return ErrorCode::OTHER;
    }

    // The texture as attributes too, which hold the file's content (the shader and uv are only for viewing it): a
    // stack of one texture layer, with the image as the file has it (or the copy Read3mf made for clamp or none
    // tiling, which the uvs were adjusted to), not the opaque copy the shader shows. As a single property its alpha
    // is ignored (3mf Materials Extension), by whoever reads it. Save3mf writes the texture back from these.
    this->bindLayerAttrs(objGdp);
    LayerAttrs* textureAttrs = this->layerAttrsFor(0, MultiType::TEXTURE);
    if (!this->layers_h.isValid() || textureAttrs == nullptr) {
        std::cerr << "Error: The texture's layer attributes couldn't be made for object id " << objID << std::endl;
        return ErrorCode::OTHER;
    }
    this->layers_h.set(primOff, UT_StringHolder("texture"));
    if (setTextureAttrs(objGdp, groupID, coordArray, poly, p1, p2, p3, textureAttrs->uv_h) != ErrorCode::SUCCESS) {
        std::cerr << "Error: Unable to set the texture layer's uvs on a triangle of object id " << objID << std::endl;
        return ErrorCode::OTHER;
    }
    textureAttrs->texture_h.set(primOff, textureData->texturePath);

    if (this->overrideShader && material_h.isValid() && this->shaderPath.length() > 0) {
        material_h.set(primOff, this->shaderPath);
        LOG_DEBUG(this->debug, "Setting materialpath to " << this->shaderPath);
    }
    if (!this->overrideShader && material_h.isValid()) {
        material_h.set(primOff, textureData->opaqueShaderPath);
        LOG_DEBUG(this->debug, "Setting materialpath to " << textureData->opaqueShaderPath);
    }

    if (this->overrideShader && !textureData->overrideJson.empty()) {
        override_h.set(primOff, textureData->overrideJson.c_str());
    } else if (this->overrideShader){     // XXXX Maybe I should just let this go with no texture instead of returning an error.
        std::cerr << "Error: Unable to set texture on the part." << std::endl;
        return ErrorCode::OTHER;
    }

    LOG_DEBUG(this->debug, "We now have " << objGdp->getNumPoints() << " points, "
        << objGdp->getNumVertices() << " vertices, and " << objGdp->getNumPrimitives() << " prims");

    LOG_DEBUG(this->debug, "Exiting handleTriangle");

    return ErrorCode::SUCCESS;
}


//
// The work a plain (not multiproperties) texture group needs once, done the first time one of its triangles is read
// rather than for every triangle: an opaque copy of its texture (plain textures are opaque), the Shader Override
// value pointing at it, and the paths on the texture's shader and opaque shader. Triangles then only look these up.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::prepareTextureGroup(int groupID, TextureGroupData& data) {
    if (data.prepared) {
        return ErrorCode::SUCCESS;
    }
    LOG_DEBUG(this->debug, "Preparing texture group " << groupID << " (texture " << data.originalTexId << ")");

    std::string newPath;
    if (makeOpaqueTexture(groupID, data.texturePath.toStdString(), newPath) != ErrorCode::SUCCESS) {
        std::cerr << "Error: Unable to make opaque texture" << std::endl;
        return ErrorCode::OTHER;
    }
    data.overrideJson = "{\"basecolor_useTexture\":1, \"basecolor_texture\":\"" + newPath + "\"}";

    if (!this->overrideShader) {
        auto its = this->shaderDict.find(data.originalTexId);
        auto ito = this->opaqueShaderDict.find(data.originalTexId);
        OP_Node* shaderNode = (its != this->shaderDict.end()) ? OPgetDirector()->findNode(its->second.c_str()) : nullptr;
        OP_Node* opaqueShaderNode = (ito != this->opaqueShaderDict.end())
            ? OPgetDirector()->findNode(ito->second.c_str()) : nullptr;
        if (!shaderNode) {
            std::cerr << "Error: Cannot find shader node we already made." << std::endl;
            return ErrorCode::OTHER;
        }
        if (!opaqueShaderNode) {
            std::cerr << "Error: Cannot find opaque shader node we already made." << std::endl;
            return ErrorCode::OTHER;
        }
        shaderNode->setString(data.texturePath.buffer(), CH_STRING_LITERAL, "basecolor_texture", 0, 0.0f);
        opaqueShaderNode->setString(newPath, CH_STRING_LITERAL, "basecolor_texture", 0, 0.0f);
        data.opaqueShaderPath = ito->second;
    }

    data.prepared = true;
    return ErrorCode::SUCCESS;
}

//
// 3mf Volumetric Extension: read an <image3d>, a stack of PNG images (one per sheet), into image3dDict. Only the
// stack's layout and the images' part names are kept here; a level set that uses it reads the images.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleImage3D(XMLElement* element) {
    int id = 0;
    if (element->QueryIntAttribute("id", &id) != XML_SUCCESS) {
        this->readError("An image3d (3mf Volumetric Extension) has no id, or one that isn't a number.");
        return ErrorCode::BAD_3MF;
    }
    Image3DData data;
    const char* nameC = element->Attribute("name");
    data.name = nameC ? nameC : "";

    XMLElement* stack = nullptr;
    for (XMLElement* child = element->FirstChildElement(); child; child = child->NextSiblingElement()) {
        if (strcmp(localName(child->Name()), "imagestack") == 0) {
            stack = child;
            break;
        }
    }
    if (!stack) {
        // The extension only defines image stacks so far; a later kind would be ignored by us
        this->addReadWarning("Image3d " + std::to_string(id) + " isn't an image stack, the only kind Read3mf "
            "currently reads. Level sets that use it are left out.");
        return ErrorCode::SUCCESS;
    }
    if (stack->QueryIntAttribute("rowcount", &data.rows) != XML_SUCCESS
        || stack->QueryIntAttribute("columncount", &data.columns) != XML_SUCCESS
        || stack->QueryIntAttribute("sheetcount", &data.sheets) != XML_SUCCESS
        || data.rows < 1 || data.columns < 1 || data.sheets < 1) {
        this->readError("The image stack of image3d " + std::to_string(id) + " needs rowcount, columncount and "
            "sheetcount, each 1 or more.");
        return ErrorCode::BAD_3MF;
    }
    for (XMLElement* sheet = stack->FirstChildElement(); sheet; sheet = sheet->NextSiblingElement()) {
        if (strcmp(localName(sheet->Name()), "imagesheet") != 0) {
            continue;
        }
        const char* pathC = sheet->Attribute("path");
        if (!pathC || !*pathC) {
            this->readError("An image sheet of image3d " + std::to_string(id) + " has no path.");
            return ErrorCode::BAD_3MF;
        }
        const std::string problem = partNameProblem(pathC);
        if (!problem.empty()) {
            this->readError("Image3d " + std::to_string(id) + " uses the image '" + std::string(pathC) + "', which "
                + problem + ", so the file is invalid.");
            return ErrorCode::BAD_3MF;
        }
        data.paths.push_back(pathC);
    }
    if (static_cast<int>(data.paths.size()) != data.sheets) {
        this->readError("Image3d " + std::to_string(id) + " says it has " + std::to_string(data.sheets)
            + " sheets, but lists " + std::to_string(data.paths.size()) + " images.");
        return ErrorCode::BAD_3MF;
    }
    // The images' own size goes. A stack whose rowcount and columncount don't match its images (some files have
    // them swapped) is read as the images are, as other readers such as Gladius do, with a warning. Every image is
    // checked against it when it's loaded (loadImageChannels()).
    {
        int width = 0;
        int height = 0;
        int channels = 0;
        const std::string first = this->extractFolder + data.paths[0];
        if (stbi_info(first.c_str(), &width, &height, &channels) && width > 0 && height > 0
            && (width != data.columns || height != data.rows)) {
            this->addReadWarning("The image stack of image3d " + std::to_string(id) + " says its images are "
                + std::to_string(data.columns) + " columns by " + std::to_string(data.rows) + " rows, but they're "
                + std::to_string(width) + " by " + std::to_string(height) + ", so the file is invalid. Read3mf "
                "reads them as they are, as other programs do.");
            data.columns = width;
            data.rows = height;
        }
    }
    this->image3dDict[id] = data;
    LOG_DEBUG(this->debug, "Image3d " << id << ": " << data.columns << " x " << data.rows << " x " << data.sheets);
    return ErrorCode::SUCCESS;
}


//
// 3mf Volumetric Extension: read a <functionfromimage3d> into functionDict.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleFunctionFromImage3D(XMLElement* element) {
    int id = 0;
    FunctionFromImageData data;
    if (element->QueryIntAttribute("id", &id) != XML_SUCCESS
        || element->QueryIntAttribute("image3did", &data.imageId) != XML_SUCCESS) {
        this->readError("A functionfromimage3d (3mf Volumetric Extension) has no id or no image3did.");
        return ErrorCode::BAD_3MF;
    }
    if (this->image3dDict.find(data.imageId) == this->image3dDict.end()) {
        this->readError("Function " + std::to_string(id) + " uses image3d " + std::to_string(data.imageId)
            + ", which isn't defined before it (or isn't an image stack).");
        return ErrorCode::BAD_3MF;
    }
    const char* nameC = element->Attribute("displayname");
    data.name = nameC ? nameC : "";
    element->QueryDoubleAttribute("valueoffset", &data.valueOffset);
    element->QueryDoubleAttribute("valuescale", &data.valueScale);
    const char* filterC = element->Attribute("filter");
    data.nearest = filterC && strcmp(filterC, "nearest") == 0;
    const char* tileNames[3] = {"tilestyleu", "tilestylev", "tilestylew"};
    for (int a = 0; a < 3; ++a) {
        const char* styleC = element->Attribute(tileNames[a]);
        if (!styleC || strcmp(styleC, "wrap") == 0) {
            data.tile[a] = 0;
        } else if (strcmp(styleC, "mirror") == 0) {
            data.tile[a] = 1;
        } else if (strcmp(styleC, "clamp") == 0) {
            data.tile[a] = 2;
        } else {
            data.tile[a] = 0;
            this->addReadWarning("Function " + std::to_string(id) + " has the unknown " + tileNames[a] + " '"
                + std::string(styleC) + "'; wrap is used instead.");
        }
    }
    this->functionDict[id] = data;
    return ErrorCode::SUCCESS;
}


// A number for a message: up to 4 significant digits
static std::string
numberText(double value) {
    std::ostringstream text;
    text << std::setprecision(4) << value;
    return text.str();
}


//
// 3mf Volumetric Extension: sampling a <functionfromimage3d> (Volumetric Extension, 2.2). The function's settings,
// and how to read one channel of its image stack, loaded by loadImageChannels(): stack[(sheet * rows + row) *
// columns + column], row 0 at v = 0, values 0 to 1.
//
struct StackSampler {
    int             count[3] = {1, 1, 1};   // columns (u), rows (v), sheets (w)
    UT_Matrix4D     toUVW;                  // object coordinates to UVW
    bool            nearest = false;
    int             tile[3] = {0, 0, 0};    // 0 wrap, 1 mirror, 2 clamp
    double          valueOffset = 0.0;
    double          valueScale = 1.0;

    static double tileCoord(double s, int style) {
        if (style == 0) return s - std::floor(s);                                       // wrap
        if (style == 1) return 1.0 - std::abs(s - 2.0 * std::floor(s / 2.0) - 1.0);     // mirror
        return std::min(1.0, std::max(0.0, s));                                         // clamp
    }
    static int tileIndex(int i, int n, int style) {
        if (style == 0) return ((i % n) + n) % n;
        if (style == 1) {
            const int m = ((i % (2 * n)) + 2 * n) % (2 * n);
            return (m < n) ? m : 2 * n - 1 - m;
        }
        return std::min(n - 1, std::max(0, i));
    }

    // The function's value at p (object coordinates), from one channel's stack
    double sample(const std::vector<float>& stack, const UT_Vector3D& p) const {
        auto texel = [&](int i, int j, int k) -> double {
            return stack[(static_cast<size_t>(k) * count[1] + j) * count[0] + i];
        };
        const UT_Vector3D uvw = p * toUVW;
        double x[3];
        for (int a = 0; a < 3; ++a) {
            x[a] = tileCoord(uvw[a], tile[a]) * count[a] - 0.5; // voxel centers are at (index + 0.5) / count
        }
        double value;
        if (nearest) {
            int idx[3];
            for (int a = 0; a < 3; ++a) {
                // halfway between two centers goes to the lower index
                idx[a] = tileIndex(static_cast<int>(std::ceil(x[a] - 0.5)), count[a], tile[a]);
            }
            value = texel(idx[0], idx[1], idx[2]);
        } else {
            int lo[3];
            int hi[3];
            double f[3];
            for (int a = 0; a < 3; ++a) {
                const double fl = std::floor(x[a]);
                f[a] = x[a] - fl;
                lo[a] = tileIndex(static_cast<int>(fl), count[a], tile[a]);
                hi[a] = tileIndex(static_cast<int>(fl) + 1, count[a], tile[a]);
            }
            auto lerp = [](double a, double b, double t) { return a + (b - a) * t; };
            const double c00 = lerp(texel(lo[0], lo[1], lo[2]), texel(hi[0], lo[1], lo[2]), f[0]);
            const double c10 = lerp(texel(lo[0], hi[1], lo[2]), texel(hi[0], hi[1], lo[2]), f[0]);
            const double c01 = lerp(texel(lo[0], lo[1], hi[2]), texel(hi[0], lo[1], hi[2]), f[0]);
            const double c11 = lerp(texel(lo[0], hi[1], hi[2]), texel(hi[0], hi[1], hi[2]), f[0]);
            value = lerp(lerp(c00, c10, f[1]), lerp(c01, c11, f[1]), f[2]);
        }
        return value * valueScale + valueOffset;
    }

    // The smallest voxel of the stack in object coordinates; 0 if the transform flattens it
    double voxelSize() const {
        if (std::abs(toUVW.determinant()) < 1e-30) {
            return 0.0;
        }
        UT_Matrix4D toObject = toUVW;
        toObject.invert();
        double voxel = 1e300;
        for (int a = 0; a < 3; ++a) {
            const UT_Vector3D edge(toObject(a, 0), toObject(a, 1), toObject(a, 2));
            voxel = std::min(voxel, edge.length() / count[a]);
        }
        return voxel;
    }
};


//
// A grid of voxels for a Houdini volume covering box plus one voxel all round, with voxels as close to voxel as fits
// the box exactly. The box and the voxel size come from the file as floats, so a box exactly 179 voxels wide can
// divide out as 179.00002; a thousandth of a voxel is allowed so it doesn't round up to 180, which would put the
// grid off the file's own voxels.
//
struct VolumeGridSpec {
    int             n[3] = {1, 1, 1};
    double          size[3] = {1.0, 1.0, 1.0};
    UT_Vector3D     origin;     // the outer corner

    VolumeGridSpec(const UT_BoundingBox& box, double voxel) {
        const double voxels[3] = {voxel, voxel, voxel};
        init(box, voxels);
    }
    // With a voxel size of its own on each axis
    VolumeGridSpec(const UT_BoundingBox& box, const double voxels[3]) {
        init(box, voxels);
    }
    void init(const UT_BoundingBox& box, const double voxels[3]) {
        const UT_Vector3D bmin(box.xmin(), box.ymin(), box.zmin());
        const UT_Vector3D bmax(box.xmax(), box.ymax(), box.zmax());
        for (int a = 0; a < 3; ++a) {
            const double extent = bmax[a] - bmin[a];
            const int inside = std::max(1, static_cast<int>(std::ceil(extent / voxels[a] - 1e-3)));
            size[a] = (extent > 0.0) ? extent / inside : voxels[a];
            n[a] = inside + 2;
            origin[a] = bmin[a] - size[a];
        }
    }
    double total() const { return static_cast<double>(n[0]) * n[1] * n[2]; }
    UT_Vector3D center(int i, int j, int k) const {
        return UT_Vector3D(origin[0] + (i + 0.5) * size[0], origin[1] + (j + 0.5) * size[1],
                           origin[2] + (k + 0.5) * size[2]);
    }
};


//
// Put a volume's voxels on the file's own where possible: when the image stack isn't rotated relative to the object,
// widen the box to the stack's voxel boundaries and use the stack's voxel size on each axis (which can differ from
// axis to axis), so the voxel centers fall on the file's and a file from Save3mf comes back unchanged. Otherwise
// gridBox and axisVoxels are left as they are: the box, filled with the smallest voxel, and the values interpolated.
//
static void
fileGrid(const StackSampler& sampler, const UT_BoundingBox& box, UT_BoundingBox& gridBox, double axisVoxels[3]) {
    {
        const UT_Matrix4D &m = sampler.toUVW; // row vectors: uvw[a] = sum over r of p[r] * m(r, a), plus m(3, a)
        bool aligned = true;
        for (int r = 0; r < 3; ++r) {
            for (int a = 0; a < 3; ++a) {
                if (r != a && std::abs(m(r, a)) > 1e-9 * (std::abs(m(r, r)) + std::abs(m(a, a)))) {
                    aligned = false;
                }
            }
        }
        for (int a = 0; a < 3 && aligned; ++a) {
            aligned = std::abs(m(a, a)) > 0.0;
        }
        if (aligned) {
            const double bmin[3] = {box.xmin(), box.ymin(), box.zmin()};
            const double bmax[3] = {box.xmax(), box.ymax(), box.zmax()};
            double lo[3];
            double hi[3];
            for (int a = 0; a < 3; ++a) {
                const double step = 1.0 / (sampler.count[a] * std::abs(m(a, a)));  // voxel size along this axis
                const double zero = -m(3, a) / m(a, a);                             // where uvw is 0: a voxel boundary
                lo[a] = zero + std::floor((bmin[a] - zero) / step + 1e-4) * step;
                hi[a] = zero + std::ceil((bmax[a] - zero) / step - 1e-4) * step;
                if (hi[a] <= lo[a]) {
                    hi[a] = lo[a] + step;
                }
                axisVoxels[a] = step;
            }
            gridBox.setBounds(lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
        }
    }
}


//
// Make a Houdini volume named name over the grid spec in gdp, with each voxel's value from value(position). A
// Houdini volume fills -1 to 1 in its own space, placed by its transform and its point (its center). Returns the
// volume, or nullptr if it couldn't be made or the read was interrupted (interrupted is then set).
//
static GEO_PrimVolume*
makeVolume(GU_Detail* gdp, const VolumeGridSpec& spec, const char* name,
           const std::function<double(const UT_Vector3D&)>& value, UT_AutoInterrupt& progress, bool& interrupted) {
    interrupted = false;
    GEO_PrimVolume* volume = static_cast<GEO_PrimVolume*>(GU_PrimVolume::build(gdp));
    if (!volume) {
        return nullptr;
    }
    {
        UT_VoxelArrayWriteHandleF voxels = volume->getVoxelWriteHandle();
        voxels->size(spec.n[0], spec.n[1], spec.n[2]);
        for (int k = 0; k < spec.n[2]; ++k) {
            if (progress.wasInterrupted()) {
                interrupted = true;
                return nullptr;
            }
            for (int j = 0; j < spec.n[1]; ++j) {
                for (int i = 0; i < spec.n[0]; ++i) {
                    voxels->setValue(i, j, k, static_cast<float>(value(spec.center(i, j, k))));
                }
            }
        }
    }
    UT_Matrix3 scale;
    scale.identity();
    for (int a = 0; a < 3; ++a) {
        scale(a, a) = static_cast<float>(0.5 * spec.n[a] * spec.size[a]);
    }
    volume->setTransform(scale);
    gdp->setPos3(volume->getPointOffset(0), UT_Vector3(spec.origin[0] + 0.5 * spec.n[0] * spec.size[0],
        spec.origin[1] + 0.5 * spec.n[1] * spec.size[1], spec.origin[2] + 0.5 * spec.n[2] * spec.size[2]));
    GA_RWHandleS(gdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "name", 1)).set(volume->getMapOffset(), name);
    return volume;
}


//
// 3mf Volumetric Extension: read the given channels (0 red, 1 green, 2 blue, 3 alpha) of an image stack into
// stacks, one array per channel: stack[(sheet * rows + row) * columns + column], row 0 at v = 0 (the bottom of the
// image, since image row 0 is the top: the highest v), values 0 to 1. Gray images give the same value for red,
// green and blue; images without alpha give 1 for it. stb_image reads 8-bit images as 16-bit too, so both are
// divided by 65535.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::loadImageChannels(const Image3DData& image, const std::vector<int>& channels,
                               std::vector<std::vector<float>>& stacks, const std::string& what) {
    const int columns = image.columns;
    const int rows = image.rows;
    const int sheets = image.sheets;
    stacks.assign(channels.size(), std::vector<float>(static_cast<size_t>(columns) * rows * sheets));
    UT_AutoInterrupt progress("Reading image stack");
    for (int k = 0; k < sheets; ++k) {
        if (progress.wasInterrupted()) {
            this->readError("The read was interrupted.");
            return ErrorCode::OTHER;
        }
        const std::string file = this->extractFolder + image.paths[k];
        int width = 0;
        int height = 0;
        int fileChannels = 0;
        stbi_us* pixels = stbi_load_16(file.c_str(), &width, &height, &fileChannels, 0);
        if (!pixels) {
            this->readError("Couldn't read the image '" + image.paths[k] + "' of " + what + ".");
            return ErrorCode::FILE_FAILURE;
        }
        if (width != columns || height != rows) {
            stbi_image_free(pixels);
            this->readError("The image '" + image.paths[k] + "' is " + std::to_string(width) + " x "
                + std::to_string(height) + ", but its image stack says " + std::to_string(columns) + " x "
                + std::to_string(rows) + ".");
            return ErrorCode::BAD_3MF;
        }
        for (size_t c = 0; c < channels.size(); ++c) {
            const int channel = channels[c];
            std::vector<float> &stack = stacks[c];
            for (int r = 0; r < rows; ++r) {
                const int j = rows - 1 - r;
                for (int i = 0; i < columns; ++i) {
                    const stbi_us* p = pixels + (static_cast<size_t>(r) * columns + i) * fileChannels;
                    float value;
                    if (channel == 3) {
                        value = (fileChannels == 2) ? p[1] : (fileChannels == 4) ? p[3] : 65535.0f;
                    } else {
                        value = (fileChannels <= 2) ? p[0] : p[channel];
                    }
                    stack[(static_cast<size_t>(k) * rows + j) * columns + i] = value / 65535.0f;
                }
            }
        }
        stbi_image_free(pixels);
        if (k == 0 || k == sheets - 1) {
            LOG_DEBUG(this->debug, "Read sheet " << k << " (" << width << " x " << height << ", " << fileChannels
                << " channel(s))");
        }
    }
    return ErrorCode::SUCCESS;
}


//
// The namespace URI that prefix is declared for, on element or the nearest element around it that declares it
// (xmlns:prefix="..."). Empty if none does.
//
static std::string
namespaceFor(const XMLElement* element, const std::string& prefix) {
    const std::string attribute = "xmlns:" + prefix;
    for (const XMLNode* node = element; node != nullptr; node = node->Parent()) {
        const XMLElement* e = node->ToElement();
        if (e == nullptr) {
            continue;
        }
        if (const char* uri = e->Attribute(attribute.c_str())) {
            return uri;
        }
    }
    return std::string();
}


//
// A name for a Houdini volume made from text from a file: letters, digits and '_', not starting with a digit, so
// VEX can bind it (@conductivity). Anything else becomes '_'; empty text becomes fallback.
//
static std::string
volumeNameFrom(const std::string& text, const std::string& fallback) {
    std::string out;
    for (unsigned char c : text) {
        out += (std::isalnum(c) || c == '_') ? static_cast<char>(c) : '_';
    }
    if (out.empty()) {
        return fallback;
    }
    if (std::isdigit(static_cast<unsigned char>(out[0]))) {
        out = "_" + out;
    }
    return out;
}


//
// 3mf Volumetric Extension: read the functionid, channel and transform of an element of a <volumedata> (a <color>,
// <property> or <materialmapping>) into field. what names the element for messages.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::readFieldRef(XMLElement* element, const std::string& what, VolumeFieldRef& field) {
    if (element->QueryIntAttribute("functionid", &field.functionId) != XML_SUCCESS) {
        this->readError(what + " has no functionid.");
        return ErrorCode::BAD_3MF;
    }
    const char* channelC = element->Attribute("channel");
    field.channel = channelC ? localName(channelC) : "";
    field.transform.identity();
    if (const char* transformC = element->Attribute("transform")) {
        if (!parseTransformString(transformC, field.transform)) {
            this->readError(what + " has a transform that isn't 12 numbers.");
            return ErrorCode::BAD_3MF;
        }
    }
    return ErrorCode::SUCCESS;
}


//
// Read the names and display colors of a <basematerials> into baseMaterialDict, for volumetric composites and the
// base_material attributes of triangles (setBaseMaterialAttrs()). (The surface pass reads base materials into
// basematDict, but only when colors are read.)
//
void
SOP_Read3mf::handleBasematerialNames(XMLElement* element) {
    int id = 0;
    if (element->QueryIntAttribute("id", &id) != XML_SUCCESS) {
        return; // the surface pass reports it
    }
    std::vector<BaseMaterialInfo> bases;
    for (XMLElement* base = element->FirstChildElement(); base; base = base->NextSiblingElement()) {
        if (strcmp(localName(base->Name()), "base") != 0) {
            continue;
        }
        BaseMaterialInfo info;
        const char* nameC = base->Attribute("name");
        info.name = nameC ? nameC : "";
        const char* colorC = base->Attribute("displaycolor");
        info.displayColor = colorC ? this->convertHexStringToPixelColor(colorC) : DEFAULT_COLOR;
        bases.push_back(info);
    }
    this->baseMaterialDict[id] = bases;
}


//
// 3mf Volumetric Extension: read a <volumedata> into volumeDataDict: its <color>, its <composite> (the
// <basematerials> it mixes and one mapping per base) and its <property> elements, each property's name resolved to
// its namespace. The values are sampled for each object that uses the volume data (addVolumeData()).
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleVolumeData(XMLElement* element) {
    int id = 0;
    if (element->QueryIntAttribute("id", &id) != XML_SUCCESS) {
        this->readError("A volumedata (3mf Volumetric Extension) has no id, or one that isn't a number.");
        return ErrorCode::BAD_3MF;
    }
    const std::string what = "Volumedata " + std::to_string(id);
    VolumeDataInfo info;
    for (XMLElement* child = element->FirstChildElement(); child; child = child->NextSiblingElement()) {
        const char* local = localName(child->Name());
        if (strcmp(local, "color") == 0) {
            if (this->readFieldRef(child, "The color of " + what, info.color) != ErrorCode::SUCCESS) {
                return ErrorCode::BAD_3MF;
            }
            info.hasColor = true;
        } else if (strcmp(local, "composite") == 0) {
            if (child->QueryIntAttribute("basematerialid", &info.compositeBaseId) != XML_SUCCESS) {
                this->readError("The composite of " + what + " has no basematerialid.");
                return ErrorCode::BAD_3MF;
            }
            for (XMLElement* mapping = child->FirstChildElement(); mapping; mapping = mapping->NextSiblingElement()) {
                if (strcmp(localName(mapping->Name()), "materialmapping") != 0) {
                    continue;
                }
                VolumeFieldRef field;
                if (this->readFieldRef(mapping, "A material mapping of " + what, field) != ErrorCode::SUCCESS) {
                    return ErrorCode::BAD_3MF;
                }
                info.materialMappings.push_back(field);
            }
        } else if (strcmp(local, "property") == 0) {
            VolumePropertyInfo property;
            const char* nameC = child->Attribute("name");
            property.qualifiedName = nameC ? nameC : "";
            const size_t colon = property.qualifiedName.find(':');
            property.name = (colon == std::string::npos) ? property.qualifiedName
                                                         : property.qualifiedName.substr(colon + 1);
            if (colon != std::string::npos) {
                property.namespaceURI = namespaceFor(child, property.qualifiedName.substr(0, colon));
            }
            property.required = child->BoolAttribute("required", false);
            if (this->readFieldRef(child, "The property '" + property.qualifiedName + "' of " + what, property.field)
                != ErrorCode::SUCCESS) {
                return ErrorCode::BAD_3MF;
            }
            if (property.name.empty()) {
                this->addReadWarning("A property of " + what + " has no name, so it's left out.");
                continue;
            }
            if (property.namespaceURI.empty()) {
                this->addReadWarning("The property '" + property.qualifiedName + "' of " + what + " isn't in a "
                    "declared namespace, as a 3mf property name must be. It's read anyway, with an empty "
                    "property_namespace attribute.");
            }
            info.properties.push_back(property);
        }
    }
    this->volumeDataDict[id] = info;
    return ErrorCode::SUCCESS;
}


//
// 3mf Volumetric Extension: sample a function, over box (an object's bounding box) plus one voxel all round, into
// Houdini volumes named names in object objID's detail: one name for a scalar channel (red, green, blue or alpha),
// three for a vector channel (color), one volume per component. The voxels are as small as the image stack's smallest
// voxel, or larger if that would be more than Maximum Voxels (with a warning: volume data usually changes slowly, so
// larger voxels lose little). With clamp01, values are clamped to 0 to 1. The volumes are invisible in the viewport,
// so they don't hide the object, and their border streaks (repeats the outermost voxels).
//
// made gets the volumes. A function that isn't an image stack (an implicit function) or a channel that doesn't fit
// gives a warning and no volumes, and the read goes on.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::addFieldVolumes(const int objID, const VolumeFieldRef& field, const UT_BoundingBox& box,
                             const std::vector<std::string>& names, bool clamp01, const std::string& what,
                             std::vector<GEO_PrimVolume*>& made) {
    made.clear();
    auto itf = this->functionDict.find(field.functionId);
    if (itf == this->functionDict.end()) {
        this->addReadWarning(what + " uses function " + std::to_string(field.functionId) + ", which isn't a "
            "functionfromimage3d (perhaps an implicit function). Read3mf doesn't currently read those, so it is left "
            "out.");
        return ErrorCode::SUCCESS;
    }
    std::vector<int> channels;
    if (names.size() == 3) {
        if (field.channel == "color") {
            channels = {0, 1, 2};
        }
    } else if (field.channel == "red") {
        channels = {0};
    } else if (field.channel == "green") {
        channels = {1};
    } else if (field.channel == "blue") {
        channels = {2};
    } else if (field.channel == "alpha") {
        channels = {3};
    }
    if (channels.empty()) {
        this->addReadWarning(what + " uses the channel '" + field.channel + "', but needs " + (names.size() == 3
            ? std::string("the vector channel 'color'") : std::string("a scalar channel: red, green, blue or alpha"))
            + ". It is left out.");
        return ErrorCode::SUCCESS;
    }
    const FunctionFromImageData &func = itf->second;
    const Image3DData &image = this->image3dDict[func.imageId];

    StackSampler sampler;
    sampler.count[0] = image.columns;
    sampler.count[1] = image.rows;
    sampler.count[2] = image.sheets;
    sampler.toUVW = UT_Matrix4D(field.transform);
    sampler.nearest = func.nearest;
    for (int a = 0; a < 3; ++a) {
        sampler.tile[a] = func.tile[a];
    }
    sampler.valueOffset = func.valueOffset;
    sampler.valueScale = func.valueScale;
    const double voxel = sampler.voxelSize();
    if (!(voxel > 0.0)) {
        this->readError(what + " has a transform that flattens it.");
        return ErrorCode::BAD_3MF;
    }
    // The voxels: the file's own where the image stack isn't rotated relative to the object (fileGrid())
    UT_BoundingBox gridBox = box;
    double axisVoxels[3] = {voxel, voxel, voxel};
    fileGrid(sampler, box, gridBox, axisVoxels);
    const double limit = this->maxVoxels * 1e6;
    VolumeGridSpec spec(gridBox, axisVoxels);
    if (spec.total() > limit) {
        const VolumeGridSpec full = spec;
        double coarser = voxel * std::cbrt(spec.total() / limit);
        spec = VolumeGridSpec(box, coarser);
        while (spec.total() > limit) {
            coarser *= 1.02; // the padding voxel all round keeps the first guess slightly too small
            spec = VolumeGridSpec(box, coarser);
        }
        this->addReadWarning(what + " would need " + std::to_string(full.n[0]) + " x " + std::to_string(full.n[1])
            + " x " + std::to_string(full.n[2]) + " voxels of " + numberText(voxel) + ", more than Maximum Voxels ("
            + std::to_string(this->maxVoxels) + " million), so it was read with voxels of " + numberText(coarser)
            + " (" + std::to_string(spec.n[0]) + " x " + std::to_string(spec.n[1]) + " x " + std::to_string(spec.n[2])
            + "). Raise Maximum Voxels to read it at the file's own voxel size.");
    }

    std::vector<std::vector<float>> stacks;
    ErrorCode err = this->loadImageChannels(image, channels, stacks, what);
    if (err != ErrorCode::SUCCESS) {
        return err;
    }
    GU_Detail* objGdp = this->objectDict[objID]->objGdpHandle.gdpNC();
    UT_AutoInterrupt progress("Reading volume data");
    for (size_t c = 0; c < channels.size(); ++c) {
        const std::vector<float> &stack = stacks[c];
        bool interrupted = false;
        GEO_PrimVolume* volume = makeVolume(objGdp, spec, names[c].c_str(), [&](const UT_Vector3D& p) {
            const double value = sampler.sample(stack, p);
            return clamp01 ? std::min(1.0, std::max(0.0, value)) : value;
        }, progress, interrupted);
        if (!volume) {
            this->readError(interrupted ? std::string("The read was interrupted.")
                                        : "Couldn't make a volume for " + what + ".");
            return ErrorCode::OTHER;
        }
        volume->setBorder(GEO_VOLUMEBORDER_STREAK, 0.0);
        volume->setVisualization(GEO_VOLUMEVIS_INVISIBLE, 0.0, 1.0);
        made.push_back(volume);
    }
    LOG_DEBUG(this->debug, what << ": " << spec.n[0] << " x " << spec.n[1] << " x " << spec.n[2] << " voxels");
    return ErrorCode::SUCCESS;
}


//
// 3mf Volumetric Extension: add the volume data volumeDataId of object objID to the object's detail, as Houdini
// volumes covering box (the object's bounding box) plus one voxel all round (addFieldVolumes()):
//   Color:      three volumes named Cd.x, Cd.y and Cd.z. Values are linear, as Houdini's Cd is: the extension takes
//               volumetric color as linear sRGB. Clamped to 0 to 1, as it says.
//   Property:   a volume named after the property's local name (a vector property: three, with .x, .y and .z),
//               with the values as the file has them, and primitive attributes property_name (the name as the file
//               has it, with its prefix, e.g. p3d:conductivity), property_namespace and property_required, so Save3mf
//               can write it back with the same prefix.
//   Composite:  one volume per base material: its share of the mix, clamped to 0 to 1 as the extension says, named
//               after its function's displayname (Save3mf writes the volume's name there) or else the base material's
//               name, with primitive attributes base_material and base_displaycolor.
// They hold the values for Save3mf's Volumes list, or for VEX.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::addVolumeData(const int objID, const int volumeDataId, const UT_BoundingBox& box) {
    const std::string ofObject = " of object " + std::to_string(objID);
    auto itv = this->volumeDataDict.find(volumeDataId);
    if (itv == this->volumeDataDict.end()) {
        this->readError("Object " + std::to_string(objID) + " uses volumedata " + std::to_string(volumeDataId)
            + ", which isn't defined before it.");
        return ErrorCode::BAD_3MF;
    }
    const VolumeDataInfo info = itv->second; // a copy: reading can't change it, but warnings may grow other tables
    GU_Detail* objGdp = this->objectDict[objID]->objGdpHandle.gdpNC();
    std::vector<GEO_PrimVolume*> made;
    ErrorCode err = ErrorCode::SUCCESS;

    if (info.hasColor) {
        err = this->addFieldVolumes(objID, info.color, box, {"Cd.x", "Cd.y", "Cd.z"}, true,
                                    "The volumetric color" + ofObject, made);
        if (err != ErrorCode::SUCCESS) {
            return err;
        }
    }

    if (info.compositeBaseId >= 0) {
        auto itb = this->baseMaterialDict.find(info.compositeBaseId);
        if (itb == this->baseMaterialDict.end()) {
            this->addReadWarning("The material mix" + ofObject + " uses basematerials "
                + std::to_string(info.compositeBaseId) + ", which isn't defined before it, so it is left out.");
        } else if (itb->second.size() != info.materialMappings.size()) {
            this->addReadWarning("The material mix" + ofObject + " has " + std::to_string(info.materialMappings.size())
                + " material mappings for the " + std::to_string(itb->second.size()) + " base materials of "
                "basematerials " + std::to_string(info.compositeBaseId) + "; a composite needs one per base material, "
                "so it is left out.");
        } else {
            const std::vector<BaseMaterialInfo> bases = itb->second;
            GA_RWHandleS baseName_h(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "base_material", 1));
            GA_Attribute* colorAttr = objGdp->addFloatTuple(GA_ATTRIB_PRIMITIVE, "base_displaycolor", 3);
            if (colorAttr) {
                colorAttr->setTypeInfo(GA_TYPE_COLOR);
            }
            GA_RWHandleV3 baseColor_h(colorAttr);
            for (size_t m = 0; m < bases.size(); ++m) {
                const VolumeFieldRef &field = info.materialMappings[m];
                auto itf = this->functionDict.find(field.functionId);
                const std::string displayName = (itf != this->functionDict.end()) ? itf->second.name : std::string();
                const std::string name = volumeNameFrom(displayName.empty() ? bases[m].name : displayName,
                                                        "material" + std::to_string(m + 1));
                err = this->addFieldVolumes(objID, field, box, {name}, true, "The material '" + bases[m].name + "'"
                                            + ofObject, made);
                if (err != ErrorCode::SUCCESS) {
                    return err;
                }
                for (GEO_PrimVolume* volume : made) {
                    if (baseName_h.isValid()) {
                        baseName_h.set(volume->getMapOffset(), bases[m].name);
                    }
                    if (baseColor_h.isValid()) {
                        baseColor_h.set(volume->getMapOffset(), bases[m].displayColor.rgb);
                    }
                }
            }
        }
    }

    if (!info.properties.empty()) {
        GA_RWHandleS propertyName_h(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "property_name", 1));
        GA_RWHandleS namespace_h(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "property_namespace", 1));
        GA_RWHandleI required_h(objGdp->addIntTuple(GA_ATTRIB_PRIMITIVE, "property_required", 1));
        for (const VolumePropertyInfo &property : info.properties) {
            const std::string name = volumeNameFrom(property.name, "property");
            std::vector<std::string> names = {name};
            if (property.field.channel == "color") {
                names = {name + ".x", name + ".y", name + ".z"};
            }
            err = this->addFieldVolumes(objID, property.field, box, names, false, "The property '"
                                        + property.qualifiedName + "'" + ofObject, made);
            if (err != ErrorCode::SUCCESS) {
                return err;
            }
            for (GEO_PrimVolume* volume : made) {
                if (propertyName_h.isValid() && namespace_h.isValid() && required_h.isValid()) {
                    propertyName_h.set(volume->getMapOffset(), property.qualifiedName);
                    namespace_h.set(volume->getMapOffset(), property.namespaceURI);
                    required_h.set(volume->getMapOffset(), property.required ? 1 : 0);
                }
            }
        }
    }
    return ErrorCode::SUCCESS;
}


//
// 3mf Volumetric Extension: make the shape of object objID from its <levelset> element, as a Houdini volume named
// "surface" (the name Save3mf's Volumes list writes level sets from by default), in the object's detail. If the
// level set has volume data (color, materials, properties), add it too (addVolumeData()).
//
// The level set's shape is where its function is below zero, inside the mesh meshid. The function is sampled as
// the extension describes (StackSampler) at the centers of a grid of voxels covering the mesh's bounding box plus
// one voxel all round (VolumeGridSpec). Where the image stack isn't rotated relative to the object, the voxels are
// the stack's own (fileGrid()), which can be longer on one axis than another, so a file from Save3mf comes back as
// it was; otherwise they're as small as the stack's smallest voxel, in object coordinates. Each voxel holds the larger of the function's value and the signed distance to the bounding box, which
// clips the shape to the box and closes it there. Values are negative inside, as in VDB and IsoOffset signed
// distances.
//
SOP_Read3mf::ErrorCode
SOP_Read3mf::handleLevelSet(XMLElement* element, const int objID) {
    const std::string what = "The level set of object " + std::to_string(objID);
    int functionId = 0;
    int meshId = 0;
    if (element->QueryIntAttribute("functionid", &functionId) != XML_SUCCESS
        || element->QueryIntAttribute("meshid", &meshId) != XML_SUCCESS) {
        this->readError(what + " has no functionid or no meshid, which a level set must have.");
        return ErrorCode::BAD_3MF;
    }
    // The mesh only bounds the level set. Like a component, it isn't placed on its own without build
    // instructions.
    this->componentIds.insert(meshId);

    UT_Matrix4 transformF;
    transformF.identity();
    if (const char* transformC = element->Attribute("transform")) {
        if (!parseTransformString(transformC, transformF)) {
            this->readError(what + " has a transform that isn't 12 numbers.");
            return ErrorCode::BAD_3MF;
        }
    }
    const char* channelC = element->Attribute("channel");
    const std::string channel = channelC ? localName(channelC) : "";
    int channelIndex = -1;
    if (channel == "red") channelIndex = 0;
    else if (channel == "green") channelIndex = 1;
    else if (channel == "blue") channelIndex = 2;
    else if (channel == "alpha") channelIndex = 3;

    auto itf = this->functionDict.find(functionId);
    if (itf == this->functionDict.end()) {
        this->addReadWarning(what + " uses function " + std::to_string(functionId) + ", which isn't a "
            "functionfromimage3d (perhaps an implicit function). Read3mf doesn't currently read those, so the "
            "object is left out.");
        return ErrorCode::SUCCESS; // the object has no geometry, so it isn't placed
    }
    const FunctionFromImageData &func = itf->second;
    if (channelIndex < 0) {
        this->readError(what + " uses the channel '" + channel + "', but a level set needs a scalar channel of an "
            "image function: red, green, blue or alpha.");
        return ErrorCode::BAD_3MF;
    }
    const Image3DData &image = this->image3dDict[func.imageId];

    auto itm = this->objectDict.find(meshId);
    const GU_Detail* meshGdp = (itm != this->objectDict.end() && itm->second->objGdpHandle.isValid())
        ? itm->second->objGdpHandle.gdp() : nullptr;
    UT_BoundingBox bbox;
    if (meshGdp) {
        meshGdp->getBBox(&bbox);
    }
    if (!meshGdp || !bbox.isValid()) {
        this->readError(what + " is bounded by object " + std::to_string(meshId) + ", which isn't a mesh defined "
            "before it.");
        return ErrorCode::BAD_3MF;
    }
    if (!element->BoolAttribute("meshbboxonly", false)) {
        this->addReadWarning("Some level sets are meant to be clipped to a mesh, but Read3mf currently clips them "
            "to the mesh's bounding box instead. Where the mesh isn't a box, the shape can come out larger.");
    }
    LOG_DEBUG(this->debug, what << ": function " << functionId << ", image3d " << func.imageId << " ("
        << image.columns << " x " << image.rows << " x " << image.sheets << "), mesh " << meshId << ", channel "
        << channel);

    StackSampler sampler;
    sampler.count[0] = image.columns;
    sampler.count[1] = image.rows;
    sampler.count[2] = image.sheets;
    sampler.toUVW = UT_Matrix4D(transformF);
    sampler.nearest = func.nearest;
    for (int a = 0; a < 3; ++a) {
        sampler.tile[a] = func.tile[a];
    }
    sampler.valueOffset = func.valueOffset;
    sampler.valueScale = func.valueScale;
    const double voxel = sampler.voxelSize();
    if (!(voxel > 0.0)) {
        this->readError(what + " has a transform that flattens it.");
        return ErrorCode::BAD_3MF;
    }
    // The voxels: the file's own where the image stack isn't rotated relative to the object (fileGrid())
    UT_BoundingBox gridBox = bbox;
    double axisVoxels[3] = {voxel, voxel, voxel};
    fileGrid(sampler, bbox, gridBox, axisVoxels);
    const VolumeGridSpec spec(gridBox, axisVoxels);
    if (spec.total() > this->maxVoxels * 1e6) {
        this->readError(what + " would need " + std::to_string(spec.n[0]) + " x " + std::to_string(spec.n[1]) + " x "
            + std::to_string(spec.n[2]) + " voxels (" + numberText(spec.total() / 1e6) + " million), more than "
            "Maximum Voxels (" + std::to_string(this->maxVoxels) + " million). Raise Maximum Voxels if your computer "
            "has the memory (about 4 MB per million voxels).");
        return ErrorCode::OTHER;
    }
    LOG_DEBUG(this->debug, "Level set grid " << spec.n[0] << " x " << spec.n[1] << " x " << spec.n[2] << ", voxel "
        << voxel);

    std::vector<std::vector<float>> stacks;
    ErrorCode err = this->loadImageChannels(image, {channelIndex}, stacks, what);
    if (err != ErrorCode::SUCCESS) {
        return err;
    }
    const std::vector<float> &stack = stacks[0];

    // The signed distance to the bounding box, negative inside
    const UT_Vector3D bmin(bbox.xmin(), bbox.ymin(), bbox.zmin());
    const UT_Vector3D bmax(bbox.xmax(), bbox.ymax(), bbox.zmax());
    const UT_Vector3D boxCenter = (bmin + bmax) * 0.5;
    const UT_Vector3D boxHalf = (bmax - bmin) * 0.5;
    auto boxDistance = [&](const UT_Vector3D& p) -> double {
        double q[3];
        double outside = 0.0;
        for (int a = 0; a < 3; ++a) {
            q[a] = std::abs(p[a] - boxCenter[a]) - boxHalf[a];
            outside += std::max(q[a], 0.0) * std::max(q[a], 0.0);
        }
        return std::sqrt(outside) + std::min(std::max(q[0], std::max(q[1], q[2])), 0.0);
    };

    GU_Detail* objGdp = this->objectDict[objID]->objGdpHandle.gdpNC();
    UT_AutoInterrupt progress("Reading level set");
    double highest = 0.0;
    bool anyInside = false;
    bool interrupted = false;
    GEO_PrimVolume* volume = makeVolume(objGdp, spec, "surface", [&](const UT_Vector3D& p) {
        const double value = std::max(sampler.sample(stack, p), boxDistance(p));
        highest = std::max(highest, value);
        anyInside = anyInside || value < 0.0;
        return value;
    }, progress, interrupted);
    if (!volume) {
        this->readError(interrupted ? std::string("The read was interrupted.")
                                    : "Couldn't make a volume for " + what + ".");
        return ErrorCode::OTHER;
    }
    LOG_DEBUG(this->debug, "Filled the voxels; values up to " << highest << (anyInside ? ", some inside" : ", none inside"));
    volume->setBorder(GEO_VOLUMEBORDER_CONSTANT, std::max(highest, spec.size[0])); // outside beyond the volume
    volume->setVisualization(GEO_VOLUMEVIS_ISO, 0.0, 1.0);                         // show the surface
    if (!anyInside) {
        this->addReadWarning(what + " has nothing inside it (its function is nowhere below zero inside its box).");
    }
    LOG_DEBUG(this->debug, what << ": " << spec.n[0] << " x " << spec.n[1] << " x " << spec.n[2] << " voxels of "
        << spec.size[0] << " x " << spec.size[1] << " x " << spec.size[2]);

    // Volume data of the level set
    int volumeDataId = 0;
    if (element->QueryIntAttribute("volumeid", &volumeDataId) == XML_SUCCESS && volumeDataId > 0) {
        err = this->addVolumeData(objID, volumeDataId, bbox);
        if (err != ErrorCode::SUCCESS) {
            return err;
        }
    }
    return ErrorCode::SUCCESS;
}
} // end HDK_Sample


//
// Set the base_material and base_displaycolor primitive attributes of the triangle primOff from its base material,
// if it has one: from the triangle's pid and p1 (base materials can't form gradients, so p1 is enough), or the
// object's pid and pindex for a triangle without a pid, or the first layer of a multiproperties group (where a
// material MUST be the first layer). Save3mf writes base materials from these attributes, so they survive a read and
// save. The attributes are made on the object's detail the first time one of its triangles needs them.
//
void
SOP_Read3mf::setBaseMaterialAttrs(XMLElement* element, const int objID, GU_Detail* objGdp, GA_Offset primOff) {
    const ObjectData* object = this->objectDict[objID];
    int pid = -1;
    int index = -1;
    if (element->QueryIntAttribute("pid", &pid) == tinyxml2::XML_SUCCESS) {
        if (element->QueryIntAttribute("p1", &index) != tinyxml2::XML_SUCCESS) {
            index = object->defaultPindex;
        }
    } else {
        pid = object->defaultColorGroup;
        index = object->defaultPindex;
    }
    if (pid < 0 || index < 0) {
        return;
    }

    // A multiproperties group whose first layer is a base material: that layer's index for this entry (a pindices
    // list shorter than the pids list means index 0, Materials Extension)
    auto multi = this->multiDict.find(pid);
    if (multi != this->multiDict.end()) {
        const MultiData &data = multi->second;
        if (data.multiTypes.empty() || data.multiTypes[0] != MultiType::BASE || data.multiPids.empty()
            || index >= static_cast<int>(data.multiPindices.size())) {
            return;
        }
        const std::vector<int> &pindices = data.multiPindices[index];
        pid = data.multiPids[0];
        index = pindices.empty() ? 0 : pindices[0];
    }

    auto found = this->baseMaterialDict.find(pid);
    if (found == this->baseMaterialDict.end() || index < 0 || index >= static_cast<int>(found->second.size())) {
        return;
    }
    const BaseMaterialInfo &info = found->second[index];

    if (this->baseAttrGdp != objGdp) {
        this->baseName_h.bind(objGdp->addStringTuple(GA_ATTRIB_PRIMITIVE, "base_material", 1));
        GA_Attribute* colorAttr = objGdp->addFloatTuple(GA_ATTRIB_PRIMITIVE, "base_displaycolor", 3);
        if (colorAttr != nullptr) {
            colorAttr->setTypeInfo(GA_TYPE_COLOR);
        }
        this->baseColor_h.bind(colorAttr);
        this->baseAttrGdp = objGdp;
    }
    if (this->baseName_h.isValid()) {
        this->baseName_h.set(primOff, UT_StringHolder(info.name));
    }
    if (this->baseColor_h.isValid()) {
        this->baseColor_h.set(primOff, info.displayColor.rgb);
    }
}
