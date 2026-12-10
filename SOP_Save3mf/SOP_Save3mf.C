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
 * We try to adhere to the 3mf Core Specification and most of the 3mf Materials
 * Specification: https://github.com/3mfconsortium
 * Signed distance volumes are written as level sets of the 3mf Volumetric Extension:
 * https://github.com/3MFConsortium/spec_volumetric
 */

#include <GU/GU_Detail.h>
#include <OP/OP_Operator.h>
#include <OP/OP_Director.h>
#include <OP/OP_AutoLockInputs.h>
#include <OP/OP_OperatorTable.h>
#include <PRM/PRM_Include.h>
#include <PRM/PRM_Conditional.h>
#include <UT/UT_DSOVersion.h>
#include <UT/UT_Matrix3.h>
#include <UT/UT_Matrix4.h>
#include <UT/UT_JSONParser.h>
#include <GA/GA_AIFJSON.h>
#include <GA/GA_Handle.h>
#include <SYS/SYS_Math.h>
//#include <stddef.h>
#include <cstddef>
#include <cstdint>
#include <string>
//#include <format> // This version of C++ is too old to use this, alas.
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <algorithm> // for std::transform
#include <cmath> // for std::pow
#include <cctype> // for std::tolower
#include <chrono>
#include <ctime>
#include <SOP/SOP_Node.h>
#include <UT/UT_Console.h>
#include <UT/UT_JSONParser.h>
#include <UT/UT_JSONValue.h>
#include <GEO/GEO_Primitive.h>
#include <GU/GU_PrimPacked.h>
#include <GEO/GEO_PrimVolume.h>
#include <GEO/GEO_PrimVDB.h>
#include <UT/UT_Interrupt.h>
#include <UT/UT_Matrix3.h>
#include <UT/UT_BoundingBox.h>
#include <map>
#include <functional>
#include <FS/FS_Writer.h>
//#include <UT/UT_Error.h>
#include <filesystem>
#include <FS/FS_Reader.h>
#include <sys/stat.h>
#include <minizip/zip.h>
#include <minizip/ioapi.h>
#include <zlib.h> 
//#include <boost/uuid/uuid.hpp>
//#include <boost/uuid/uuid_generators.hpp>
//#include <boost/uuid/uuid_io.hpp>
#include <random>
#include <array>
#include "SOP_Save3mf.h"

namespace fs = std::filesystem;
using namespace HDK_Sample;

// Defined further down, used before that.
static std::vector<GA_Offset>   allPrims(const GU_Detail* gdp);
static std::string              transformString(const UT_Matrix4D& m);

// Provide entry point for installing this SOP.
void
newSopOperator(OP_OperatorTable *table)
{
    table->addOperator(new OP_Operator(
        "hdk_save3mf",
        "Save3mf",
        SOP_Save3mf::myConstructor,
        SOP_Save3mf::myTemplateList,
        1,
        1,
        //OP_Node::Type::SOP));
        0)); // What is this last param? In Flatten it is set to NULL, but what does it do?
}

// SOP parameter names.
static PRM_Name names[] = {
    PRM_Name("flip", "Flip Normals"),   // Houdini has the opposite winding order
    PRM_Name("usedShaderOverride", "Uses Shader Override"), // Uses one shader for many textures
    PRM_Name("debug", "Debug"),         // Some extra info printed to std::clog
    PRM_Name("timer", "Timer"),         // Set timer to record how long it takes
    PRM_Name("debugfiles", "Debug Files"),  // Leave tmp files available for debugging
    PRM_Name("mesh", "Mesh Name (optional)"), // Name your mesh if you'd like
    PRM_Name("filename", "File Name"),  // 3mf file name
    PRM_Name("title", "Title (optional)"), // 3mf header option
    PRM_Name("description", "Description (optional)"), // 3mf header option
    PRM_Name("designer", "Designer (optional)"),   // 3mf header option
    PRM_Name("saveBtn", "Save"),        // Save it
    // Listed last so the indices above don't shift. The order in the parameter pane is set by myTemplateList.
    PRM_Name("convertSRGB", "Convert sRGB"), // Houdini's Cd is linear, 3mf colors are sRGB
    PRM_Name("splitObjects", "Split into Objects"), // One 3mf object per value of a primitive attribute
    PRM_Name("objectAttrib", "Object Attribute"),   // The primitive attribute to split by
    PRM_Name("allowPacked", "Write Packed Primitives as Instances"), // Write packed primitives as 3mf instances
    PRM_Name("copyright", "Copyright (optional)"),          // 3mf header option
    PRM_Name("licenseterms", "License Terms (optional)"),   // 3mf header option
    PRM_Name("rating", "Rating (optional)"),                // 3mf header option
    PRM_Name("creationdate", "Creation Date (optional)"),   // 3mf header option
    PRM_Name("volumes", "Volumes"),                         // The Volumes list: volumes to write, and as what
    PRM_Name("volumeBitDepth", "Bit Depth"),                // Bits per voxel in the volumes' PNG images
    PRM_Name("distanceRange", "Distance Range"),            // Distances kept in the level sets (0 = all)
    PRM_Name("requireVolumetric", "Require Volumetric Extension"), // Mark the extension required for any volume data
    PRM_Name("materialAttrib", "Material Attribute"),       // String primitive attribute naming base materials
};

// Bit Depth menu
static PRM_Name     bitDepthChoices[] = {
    PRM_Name("8bit", "8-bit"),
    PRM_Name("16bit", "16-bit"),
    PRM_Name(0),
};
static PRM_ChoiceList   bitDepthMenu(PRM_CHOICELIST_SINGLE, bitDepthChoices);

// The Volumes list: one entry per name pattern, each with a role, and for Property and Material the fields that
// role needs, shown only for it. (# is replaced by the entry's number.)
static PRM_Name     volumeEntryNames[] = {
    PRM_Name("volumeName#", "Volume Name"),
    PRM_Name("volumeRole#", "Role"),
    PRM_Name("propertyName#", "Property Name"),
    PRM_Name("propertyNamespace#", "Namespace"),
    PRM_Name("propertyRequired#", "Required"),
    PRM_Name("materialName#", "Base Name"),
    PRM_Name("materialColor#", "Display Color"),
};
// New roles go at the end, so the role saved with an existing scene keeps its meaning.
static PRM_Name     volumeRoleChoices[] = {
    PRM_Name("levelset", "Level Set"),
    PRM_Name("color", "Color"),
    PRM_Name("property", "Property"),
    PRM_Name("material", "Material"),
    PRM_Name(0),
};
static PRM_ChoiceList   volumeRoleMenu(PRM_CHOICELIST_SINGLE, volumeRoleChoices);
static PRM_Default  volumeNameDefault(0, "surface"); // The name VDB from Polygons and IsoOffset give an SDF
static PRM_Default  volumeRoleDefault(0);            // Level Set
static PRM_Default  volumesCountDefault(1);          // One entry: surface, as a level set
static PRM_Default  propertyNameDefault(0, "");      // empty: the volume's name
static PRM_Default  propertyNamespaceDefault(0, ""); // empty: the volume's property_namespace attribute
static PRM_Default  propertyRequiredDefault(1);      // design intent MUST be marked required (Volumetric Extension)
static PRM_Default  materialNameDefault(0, "");      // empty: the volume's base_material attribute, or its name
static PRM_Default  materialColorDefaults[] = { PRM_Default(0.5), PRM_Default(0.5), PRM_Default(0.5) };
// Fields shown only for one role. Conditions in one pair of braces must all hold, so each is hidden only when the
// Role is neither the menu's index (2 Property, 3 Material) nor its token, whichever Houdini compares a menu by.
static PRM_Conditional  propertyOnly("{ volumeRole# != 2 volumeRole# != \"property\" }", PRM_CONDTYPE_HIDE);
static PRM_Conditional  materialOnly("{ volumeRole# != 3 volumeRole# != \"material\" }", PRM_CONDTYPE_HIDE);
static PRM_Template volumeEntryTemplates[] = {
    PRM_Template(PRM_STRING,    1, &volumeEntryNames[0], &volumeNameDefault, 0, 0, 0, 0, 1, "Names of the volumes (VDB or Houdini volumes, by their name attribute) this entry writes. Space-separated, with * and ? wildcards and ^ to exclude, e.g. surface or body*. For Color, a vector volume with this name, or three volumes with this name plus .x, .y, .z (or .r, .g, .b), e.g. Cd. For Property, a scalar volume, or a vector property made like a color. For Material, scalar volumes."),
    PRM_Template(PRM_ORD,       1, &volumeEntryNames[1], &volumeRoleDefault, &volumeRoleMenu, 0, 0, 0, 1, "What the volumes are written as. Level Set: a signed distance field (negative inside) written as an object whose shape is its zero surface. Color: linear Cd, the color throughout the inside of the objects with the same object id (or of every object, for id 0). Property: a value (or a vector of three) of a named physical property, such as conductivity, throughout the inside of those objects. Material: how much of one printing material goes into the mix at each point inside those objects (0 to 1)."),
    PRM_Template(PRM_STRING,    1, &volumeEntryNames[2], &propertyNameDefault, 0, 0, 0, 0, 1, "The property's name, e.g. conductivity: letters, digits, _, - and ., not starting with a digit. Optionally with a prefix and a colon, e.g. p3d:conductivity, to choose the abbreviation the file uses for the Namespace (otherwise pr1, pr2 and so on); m, p, v, i and names starting with xml are taken. Empty: the volume's property_name attribute (Read3mf sets it), or else the volume's own name. Its meaning and units are whatever the Namespace defines.", &propertyOnly),
    PRM_Template(PRM_STRING,    1, &volumeEntryNames[3], &propertyNamespaceDefault, 0, 0, 0, 0, 1, "The URI of the namespace that defines the property, e.g. http://www.example.com/3mf/properties/2026/12. No 3mf extension defines property names yet, so use your own (or your printer maker's), and agree with whoever prints the file what it means: the property's meaning, units and how it combines with color and materials are up to the namespace's owner. Empty: the volume's property_namespace attribute, which Read3mf sets.", &propertyOnly),
    PRM_Template(PRM_TOGGLE,    1, &volumeEntryNames[4], &propertyRequiredDefault, 0, 0, 0, 0, 1, "Mark the property as required: the design needs it, and a program that can't honor it must warn. On (the default), as the Volumetric Extension says it MUST be for any property the design depends on. A file with a required property also marks the Volumetric Extension as required, so programs that don't know the extension refuse the file rather than print it without the property.", &propertyOnly),
    PRM_Template(PRM_STRING,    1, &volumeEntryNames[5], &materialNameDefault, 0, 0, 0, 0, 1, "The name of the printing material, as the printer should know it, e.g. PA12 or Silver-filled PA12. Empty: the volume's base_material attribute (Read3mf sets it, along with base_displaycolor), or else the volume's name, with the Display Color below.", &materialOnly),
    PRM_Template(PRM_RGB,       3, &volumeEntryNames[6], materialColorDefaults, 0, 0, 0, 0, 1, "The color software shows the material in (the base material's displaycolor). It doesn't say what color the material prints. Encoded as sRGB with Convert sRGB, as surface colors are. Used when Base Name is set, or when the volume has no base_displaycolor attribute.", &materialOnly),
    PRM_Template(),
};

// SOP parameter defaults
static PRM_Default  flipit(1);  // Houdini winds in opposite order of 3mf
static PRM_Default  usedOverride(0); // For now assume we're using a part imported via Read3mf()
static PRM_Default  convertit(1); // Houdini's Cd is linear and 3mf colors are sRGB, so convert by default
static PRM_Default  debugit(0);
static PRM_Default  timeit(0);
static PRM_Default  debugfilesn(0);
// Empty, so each object is named by its mesh_name primitive attribute unless a name is typed in. (Before, the
// default was "my-mesh", which named every object that and set mesh_name aside. A parameter left at its default
// isn't stored in the hip file, so existing nodes that never changed it now use mesh_name too.)
static PRM_Default  meshn(0, "");
// Next to the hip file. (Before, "my-model.3mf" went to Houdini's current folder, which is hard to predict. A
// parameter left at its default isn't stored in the hip file, so existing nodes that never changed it now write
// next to their hip file too.)
static PRM_Default  filen(0, "$HIP/my-model.3mf");
static PRM_Default  titlen(0, "Model Saved from Houdini");
static PRM_Default  descriptionn(0, "");
static PRM_Default  designern(0, "");
static PRM_Default  copyrightn(0, "");
static PRM_Default  licensetermsn(0, "");
static PRM_Default  ratingn(0, "");
static PRM_Default  creationdaten(0, "");
// Off by default: a parameter left at its default isn't stored in the hip file, so a default of on would
// change what existing Save3mf nodes write (files from Read3mf carry object_id).
static PRM_Default  splitn(0);
static PRM_Default  objectattribn(0, "object_id"); // The attribute Read3mf writes
static PRM_Default  allowpackedn(0);    // Off: packed input is an error, as in earlier versions
static PRM_Default  bitdepthn(1);       // 16-bit, as the Volumetric Extension recommends for distances
static PRM_Default  distancerangen(0.0); // The volume's own range of values
static PRM_Range    distanceRangeRange(PRM_RANGE_RESTRICTED, 0.0, PRM_RANGE_UI, 5.0);
static PRM_Default  materialattribn(0, "base_material"); // The attribute Read3mf writes

// The folders the parameters are in, and how many parameters each holds (myTemplateList; the Volumes list counts
// as one)
static PRM_Name     foldersName("folders", "Folders");
static PRM_Default  folders[] = {
    PRM_Default(5, "Objects"),
    PRM_Default(3, "Color & Materials"),
    PRM_Default(4, "Volumes"),
    PRM_Default(7, "Metadata"),
    PRM_Default(3, "Debug and Timing"),
};

// SOP parameter template
// type, vector size, nameptr, defaultsptr, choiceptr, rangeptr, callbackfunc, ...
// To set help text, though, you need the spareptr to be set to 0 and the the paramgroup set to 1.
PRM_Template
SOP_Save3mf::myTemplateList[] = {
    PRM_Template(PRM_FILE_E,	1, &names[6], &filen, 0, 0, 0, 0, 1, "Name of the 3mf output file. The default, $HIP/my-model.3mf, writes it next to the hip file. If this parameter is empty and a detail string attribute out_filename is set, then that attribute value will be used."),
    PRM_Template(PRM_CALLBACK,  1, &names[10], 0, 0, 0, &SOP_Save3mf::save, 0, 1, "Save the 3mf model."),
    PRM_Template(PRM_SWITCHER,  sizeof(folders) / sizeof(PRM_Default), &foldersName, folders),
    // Objects
    PRM_Template(PRM_TOGGLE,    1, &names[12], &splitn, 0, 0, 0, 0, 1, "Write one 3mf object per distinct value of the Object Attribute, instead of a single object for the whole input."),
    PRM_Template(PRM_STRING,    1, &names[13], &objectattribn, 0, 0, 0, 0, 1, "Primitive attribute holding each primitive's object id. With an integer attribute, the values (1 or greater) become the objects' ids in the file: with Split into Objects on, one object per value; with it off, the single object takes the first primitive's value. A string attribute can be used for splitting, with the objects numbered automatically. The default, object_id, is the attribute Read3mf adds."),
    PRM_Template(PRM_STRING,	1, &names[5], &meshn, 0, 0, 0, 0, 1, "Optional name for the objects in the 3mf file. Empty (the default): each object is named by its mesh_name primitive attribute, which Read3mf writes. Set: this name is given to every object, and any mesh_name attribute is ignored, with a warning. Handy for a model with a single object."),
    PRM_Template(PRM_TOGGLE,    1, &names[14], &allowpackedn, 0, 0, 0, 0, 1, "Write packed primitives as 3mf instances: each distinct packed geometry is written once, as an object, and each packed primitive becomes a build item placing it with its transform. Packs inside packs become 3mf components. Off: packed primitives are an error; unpack them first."),
    PRM_Template(PRM_TOGGLE,	1, &names[0], &flipit, 0, 0, 0, 0, 1, "Flip Houdini normals to match 3mf normals."),
    // Color & Materials
    PRM_Template(PRM_TOGGLE,    1, &names[11], &convertit, 0, 0, 0, 0, 1, "Encode Houdini's linear Cd colors as sRGB in the 3mf file. 3mf uses sRGB colors, but this toggle exists to accommodate previous versions of the exporter - v3.0 and before - that used linear colors instead."),
    PRM_Template(PRM_STRING,    1, &names[23], &materialattribn, 0, 0, 0, 0, 1, "String primitive attribute naming each triangle's base material (3mf Core Specification), e.g. PA12, as the printer or print-prep software should know it. Triangles with the same name share one material. Display colors come from the base_displaycolor primitive attribute (linear, encoded with Convert sRGB), or else mid-gray. If an object has a material on any triangle, every triangle of that object needs one. The default, base_material, is the attribute Read3mf adds. Without the attribute, no materials are written."),
    PRM_Template(PRM_TOGGLE,    1, &names[1], &usedOverride, 0, 0, 0, 0, 1, "Uses a single shader for many textures."),
    // Volumes
    PRM_Template(PRM_MULTITYPE_LIST, volumeEntryTemplates, 1, &names[19], &volumesCountDefault, 0, 0, "Volumes to write with the 3mf Volumetric Extension, one entry per name: signed distance volumes as level set objects; color, property and material volumes as what fills the objects with the same object id. Volumes not named here are left out, with a warning."),
    PRM_Template(PRM_TOGGLE,    1, &names[22], PRMzeroDefaults, 0, 0, 0, 0, 1, "Mark the 3mf Volumetric Extension as required whenever the file has volume data (color, materials or properties), so a program that doesn't understand the extension refuses the file instead of printing the meshes without it. Turn it on when the part doesn't work or look right without its volume data, e.g. a conductive trace. Off (the default): only level sets and required properties mark it required, and other volume data is optional."),
    PRM_Template(PRM_ORD,       1, &names[20], &bitdepthn, &bitDepthMenu, 0, 0, 0, 1, "Bits per voxel in the PNG images that hold the volumes. 16-bit (the default, and what the 3mf Volumetric Extension recommends) keeps values to 1/65535 of the stored range; 8-bit to 1/255 of it, which is only enough for level sets with a small Distance Range, and makes dark linear colors coarse."),
    PRM_Template(PRM_FLT,       1, &names[21], &distancerangen, 0, &distanceRangeRange, 0, 0, 1, "0 (the default): store the volume's whole range of values. Otherwise distances are clamped to plus or minus this (in model units, millimeters), so the stored steps are finer. Only the values near the surface shape it, so 3 to 5 voxel sizes is plenty; less than 2 voxel sizes can make the surface lumpy. Mostly useful with 8-bit."),
    // Metadata
    PRM_Template(PRM_STRING,    1, &names[7], &titlen, 0, 0, 0, 0, 1, "Optional title to include in the 3mf header. If this parameter is empty and a detail string attribute out_title is set, that attribute value will be used."),
    PRM_Template(PRM_STRING,    1, &names[8], &descriptionn, 0, 0, 0, 0, 1, "Optional description to include in the 3mf header. If this parameter is empty and a detail string attribute out_description is set, that attribute value will be used."),
    PRM_Template(PRM_STRING,    1, &names[9], &designern, 0, 0, 0, 0, 1, "Optional designer's name to include in the 3mf header. If this parameter is empty and a detail string attribute out_designer is set, that attribute value will be used."),
    PRM_Template(PRM_STRING,    1, &names[15], &copyrightn, 0, 0, 0, 0, 1, "Optional copyright notice to include in the 3mf header, e.g. (c) 2026 Palace3D. If this parameter is empty and a detail string attribute out_copyright is set, that attribute value will be used."),
    PRM_Template(PRM_STRING,    1, &names[16], &licensetermsn, 0, 0, 0, 0, 1, "Optional license terms to include in the 3mf header, e.g. CC BY-NC 4.0, or the terms under which the model may be printed. If this parameter is empty and a detail string attribute out_licenseterms is set, that attribute value will be used."),
    PRM_Template(PRM_STRING,    1, &names[17], &ratingn, 0, 0, 0, 0, 1, "Optional rating to include in the 3mf header. The 3mf specification doesn't define its form, so any text will do. If this parameter is empty and a detail string attribute out_rating is set, that attribute value will be used."),
    PRM_Template(PRM_STRING,    1, &names[18], &creationdaten, 0, 0, 0, 0, 1, "Optional date the model was first created, to include in the 3mf header, e.g. 2026-11-29. Any text will do. If this parameter is empty and a detail string attribute out_creationdate is set, that attribute value will be used. The modification date is always written, as the time of the save."),
    // Debug and Timing
    PRM_Template(PRM_TOGGLE,    1, &names[3], &timeit, 0, 0, 0, 0, 1, "Report the time it took to save the model."),
    PRM_Template(PRM_TOGGLE,    1, &names[4], &debugfilesn, 0, 0, 0, 0, 1, "Preserve intermediate model files in your temp folder for inspection."),
    PRM_Template(PRM_Type(PRM_TOGGLE) | PRM_TYPE_INVISIBLE,    1, &names[2], &debugit, 0, 0, 0, 0, 1, "Print debug information."),
    PRM_Template(),
};


/*
 * --------------------------------------------------------------------------------
 * UTILITY FUNCTIONS
 * --------------------------------------------------------------------------------
 */


//
// Generate a pseudo-UUID string using standard C++ randomization since we cannot use Boost
// or C++20 <uuid>. This generates 16 random bytes and formats them as a standard 8-4-4-4-12
// hexadecimal UUID string. I'm hoping this is "unique enough."
//
std::string generatePseudoUUID() {
    // Initialize a Mersenne Twister engine seeded by a hardware source
    std::random_device rd;
    std::mt19937 generator(rd());
    // Get 16 bytes of random data (128 bits)
    std::array<uint8_t, 16> random_bytes;
    for (uint8_t& byte : random_bytes) {
        byte = static_cast<uint8_t>(generator() & 0xFF);
    }
    std::stringstream st;
    st << std::hex << std::uppercase << std::setfill('0');
    // 8 hex chars (4 bytes)
    for (int i = 0; i < 4; ++i) {
        st << std::setw(2) << static_cast<int>(random_bytes[i]);
    }
    st << '-';
    // 4 hex chars (2 bytes)
    for (int i = 4; i < 6; ++i) {
        st << std::setw(2) << static_cast<int>(random_bytes[i]);
    }
    st << '-';
    // 4 hex chars (2 bytes)
    for (int i = 6; i < 8; ++i) {
        st << std::setw(2) << static_cast<int>(random_bytes[i]);
    }
    st << '-';
    // 4 hex chars (2 bytes)
    for (int i = 8; i < 10; ++i) {
        st << std::setw(2) << static_cast<int>(random_bytes[i]);
    }
    st << '-';
    // 12 hex chars (6 bytes)
    for (int i = 10; i < 16; ++i) {
        st << std::setw(2) << static_cast<int>(random_bytes[i]);
    }
    return st.str();
}


//
// Houdini's Cd is linear, but 3mf colors are sRGB. Encode one channel from linear to sRGB
// (IEC 61966-2-1 transfer function). The input is clamped to [0, 1] first, since Cd can hold
// out-of-range values; NaN comes out as 0.
//
static inline float
linearToSRGB(float c) {
    if (!(c > 0.0f)) {  // Negative or NaN
        return 0.0f;
    }
    if (c > 1.0f) {
        c = 1.0f;
    }
    const double v = static_cast<double>(c);
    return static_cast<float>(v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055);
}


//
// Convert color in floats to a string. If encodeSRGB is true the incoming values are linear
// and get encoded to sRGB first; if false they are written as they are.
//
std::string
convertColor(std::array<float, 3> CdFloat, bool encodeSRGB) {
    std::array<int, 3> CdInt;
    for (size_t i = 0; i < CdFloat.size(); ++i) {
        float c = CdFloat[i];
        if (encodeSRGB) {
            c = linearToSRGB(c);
        }
        float tmpF = c * 255.0f + 0.5f;
        int tmpI = static_cast<int>(tmpF);
        CdInt[i] = std::min(255, std::max(0, tmpI));
    }
    {
        std::stringstream st;
        st << std::hex << std::uppercase << std::setfill('0');
        for (int component : CdInt) {
            st << std::setw(2) << component;
        }
        return st.str();
    }
}


//
// A texture coordinate as written in a <m:texture2dgroup>. Six decimals: a millionth of the image, well under a pixel
// even for a 16K texture. (Before exporter 4.1 there were three, up to about four pixels off on a 4K texture.)
//
static std::string
texCoordText(const UT_Vector2& uv) {
    std::stringstream st;
    st << std::fixed << std::setprecision(6) << "  <m:tex2coord u=\"" << uv[0] << "\" v=\"" << uv[1] << "\"/>\n";
    return st.str();
}


//
// Make text safe to put inside an XML attribute value or element: &, <, >, " and ' become entities.
// Names and metadata can come from anywhere (e.g. mesh_name from another program's file).
//
std::string
xmlEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&':  out += "&amp;"; break;
        case '<':  out += "&lt;"; break;
        case '>':  out += "&gt;"; break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:   out += c; break;
        }
    }
    return out;
}


//
// The name attribute of a 3mf object, with its leading space: name="..." with the text escaped, or nothing for an
// empty name, since the attribute is optional (3mf Core Specification) and an empty one names nothing.
//
static std::string
nameAttribute(const std::string& name) {
    if (name.empty()) {
        return std::string();
    }
    return " name=\"" + xmlEscape(name) + "\"";
}


//
// A number as text for an XML attribute, with enough digits to round-trip a float, and no "-0".
//
static std::string
numberString(double value) {
    if (value == 0.0) {
        value = 0.0; // turns -0 into 0
    }
    std::stringstream st;
    st << std::setprecision(9) << value;
    return st.str();
}


//
// True if text matches a pattern with the wildcards * (any run of characters) and ? (any one character).
//
static bool
globMatch(const char* pattern, const char* text) {
    if (*pattern == '\0') {
        return *text == '\0';
    }
    if (*pattern == '*') {
        // * matches nothing, or one more character
        return globMatch(pattern + 1, text) || (*text != '\0' && globMatch(pattern, text + 1));
    }
    if (*text == '\0') {
        return false;
    }
    if (*pattern == '?' || *pattern == *text) {
        return globMatch(pattern + 1, text + 1);
    }
    return false;
}


//
// True if a name matches a space-separated list of patterns (see globMatch()). A pattern starting with ^ takes
// the names it matches back out, as in Houdini's own name patterns: "* ^density" is every name but density.
//
static bool
namePatternMatch(const std::string& patterns, const std::string& name) {
    std::istringstream list(patterns);
    std::string pattern;
    bool matched = false;
    while (list >> pattern) {
        if (pattern[0] == '^') {
            if (globMatch(pattern.c_str() + 1, name.c_str())) {
                matched = false;
            }
        } else if (globMatch(pattern.c_str(), name.c_str())) {
            matched = true;
        }
    }
    return matched;
}


//
// text without the spaces, tabs and line breaks at its start and end
//
static std::string
trimmed(const std::string& text) {
    const char* space = " \t\r\n";
    const size_t first = text.find_first_not_of(space);
    if (first == std::string::npos) {
        return std::string();
    }
    return text.substr(first, text.find_last_not_of(space) - first + 1);
}


//
// True if text can be the local part of an XML qualified name (an NCName), as a 3mf property name must be: letters,
// digits, '_', '-' and '.', not starting with a digit, '-' or '.'. Bytes beyond ASCII (letters of other alphabets in
// UTF-8) are allowed.
//
static bool
isXmlName(const std::string& text) {
    if (text.empty()) {
        return false;
    }
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const bool letter = std::isalpha(c) || c == '_' || c >= 0x80;
        if (i == 0 ? !letter : !(letter || std::isdigit(c) || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}


//
// A name turned into something safe for a folder name in the package: lower case letters, digits, '-' and '_'.
// Anything else becomes '_'. An empty name becomes "volume".
//
static std::string
safeFolderName(const std::string& name) {
    std::string out;
    for (unsigned char c : name) {
        if (std::isalnum(c)) {
            out += static_cast<char>(std::tolower(c));
        } else if (c == '-' || c == '_') {
            out += static_cast<char>(c);
        } else {
            out += '_';
        }
    }
    return out.empty() ? std::string("volume") : out;
}


//
// Write a PNG of width x height pixels, row 0 at the top, with 1 channel (grayscale) or 3 (RGB) and 8 or 16 bits
// per sample (samples are then 0-255 or 0-65535, interleaved RGBRGB... for 3 channels). stb_image_write can only
// write 8 bits, and the 3mf Volumetric Extension recommends 16, so this writes the PNG itself with zlib. Each row
// uses the "Up" filter (the difference from the row above), which suits smooth data like distance fields and
// compresses it well. Returns false on failure.
//
static bool
writePNG(const std::string& path, int width, int height, int channels, int bitDepth,
         const std::vector<uint16_t>& samples) {
    if (width <= 0 || height <= 0 || (bitDepth != 8 && bitDepth != 16) || (channels != 1 && channels != 3)
        || samples.size() != static_cast<size_t>(width) * height * channels) {
        return false;
    }
    const size_t bytesPerSample = (bitDepth == 16) ? 2 : 1;
    const size_t samplesPerRow = static_cast<size_t>(width) * channels;
    const size_t rowBytes = samplesPerRow * bytesPerSample;

    // The raw image: each row is a filter type byte followed by the row's bytes (16-bit samples big-endian).
    std::vector<unsigned char> raw((rowBytes + 1) * height);
    std::vector<unsigned char> row(rowBytes);
    std::vector<unsigned char> previous(rowBytes, 0); // the row above the first counts as zeros
    for (int y = 0; y < height; ++y) {
        const uint16_t* src = samples.data() + static_cast<size_t>(y) * samplesPerRow;
        for (size_t x = 0; x < samplesPerRow; ++x) {
            if (bitDepth == 16) {
                row[2 * x] = static_cast<unsigned char>(src[x] >> 8);
                row[2 * x + 1] = static_cast<unsigned char>(src[x] & 0xFF);
            } else {
                row[x] = static_cast<unsigned char>(src[x] & 0xFF);
            }
        }
        unsigned char* dst = raw.data() + static_cast<size_t>(y) * (rowBytes + 1);
        dst[0] = 2; // filter type "Up"
        for (size_t i = 0; i < rowBytes; ++i) {
            dst[1 + i] = static_cast<unsigned char>(row[i] - previous[i]);
        }
        previous.swap(row);
    }

    uLongf compressedSize = compressBound(static_cast<uLong>(raw.size()));
    std::vector<unsigned char> compressed(compressedSize);
    if (compress2(compressed.data(), &compressedSize, raw.data(), static_cast<uLong>(raw.size()),
                  Z_DEFAULT_COMPRESSION) != Z_OK) {
        return false;
    }
    compressed.resize(compressedSize);

    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }
    auto put32 = [&](uint32_t v) {
        const unsigned char b[4] = {static_cast<unsigned char>(v >> 24), static_cast<unsigned char>(v >> 16),
                                    static_cast<unsigned char>(v >> 8), static_cast<unsigned char>(v)};
        out.write(reinterpret_cast<const char*>(b), 4);
    };
    auto chunk = [&](const char* type, const unsigned char* data, size_t length) {
        put32(static_cast<uint32_t>(length));
        out.write(type, 4);
        if (length > 0) {
            out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(length));
        }
        uLong crc = crc32(0L, Z_NULL, 0);
        crc = crc32(crc, reinterpret_cast<const Bytef*>(type), 4);
        if (length > 0) {
            crc = crc32(crc, data, static_cast<uInt>(length));
        }
        put32(static_cast<uint32_t>(crc));
    };

    static const unsigned char signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    out.write(reinterpret_cast<const char*>(signature), 8);
    unsigned char ihdr[13];
    const uint32_t w = static_cast<uint32_t>(width);
    const uint32_t h = static_cast<uint32_t>(height);
    ihdr[0] = w >> 24; ihdr[1] = w >> 16; ihdr[2] = w >> 8; ihdr[3] = w;
    ihdr[4] = h >> 24; ihdr[5] = h >> 16; ihdr[6] = h >> 8; ihdr[7] = h;
    ihdr[8] = static_cast<unsigned char>(bitDepth);
    ihdr[9] = (channels == 3) ? 2 : 0;  // color type: RGB or grayscale
    ihdr[10] = 0;   // compression: deflate
    ihdr[11] = 0;   // filtering: adaptive (per-row filter types)
    ihdr[12] = 0;   // no interlacing
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", compressed.data(), compressed.size());
    chunk("IEND", nullptr, 0);
    out.close();
    return out.good();
}


//
// True if a primitive is a volume: a VDB or a Houdini volume.
//
static bool
isVolumePrimitive(const GA_Primitive* prim) {
    return dynamic_cast<const GEO_PrimVDB*>(prim) != nullptr || dynamic_cast<const GEO_PrimVolume*>(prim) != nullptr;
}


//
// The voxels of a volume to write as an image stack: index lo to lo + count - 1 on each axis, the position of
// voxel lo, and the axes (as the rows of a matrix: the step in position from one voxel to the next), so that
// position = origin + (index - lo) * axes with Houdini's row vectors.
//
struct VoxelGrid {
    int             lo[3] = {0, 0, 0};
    int             count[3] = {0, 0, 0};
    UT_Vector3D     origin;
    UT_Matrix3D     axes;
    double          voxelSize = 0.0;    // the shortest of the three axes
};

// The position of voxel (i, j, k) of a VDB or Houdini volume
static UT_Vector3D
voxelPosition(const GA_Primitive* prim, int i, int j, int k) {
    UT_Vector3 p;
    if (const GEO_PrimVDB* vdb = dynamic_cast<const GEO_PrimVDB*>(prim)) {
        vdb->indexToPos(i, j, k, p);
    } else if (const GEO_PrimVolume* vol = dynamic_cast<const GEO_PrimVolume*>(prim)) {
        vol->indexToPos(i, j, k, p);
    }
    return UT_Vector3D(p);
}

// The value of voxel (i, j, k) of a scalar VDB or Houdini volume
static double
voxelValue(const GA_Primitive* prim, int i, int j, int k) {
    if (const GEO_PrimVDB* vdb = dynamic_cast<const GEO_PrimVDB*>(prim)) {
        return vdb->getValueAtIndexF(i, j, k);
    }
    if (const GEO_PrimVolume* vol = dynamic_cast<const GEO_PrimVolume*>(prim)) {
        return vol->getValueAtIndex(i, j, k);
    }
    return 0.0;
}

//
// Work out the voxels to write from a VDB or Houdini volume: for a Houdini volume all of them, for a VDB its active
// voxels plus one voxel all round. Each axis is measured across the whole volume, first voxel to last, divided by the
// number of steps: positions come as single-precision floats, so a one-voxel step is only good to about a millionth
// of a millimeter, an error that grows a few hundred times over the width of the volume. 3mf can only map an image
// stack with an affine transform, so check that this one is affine (a frustum-shaped volume, as some camera tools
// make, isn't) at the far corner and the center, allowing for float rounding. Returns what's wrong, for a message
// that starts with the volume's description, or an empty string.
//
static std::string
findVoxelGrid(const GA_Primitive* prim, VoxelGrid& grid) {
    const GEO_PrimVDB* vdb = dynamic_cast<const GEO_PrimVDB*>(prim);
    const GEO_PrimVolume* vol = vdb ? nullptr : dynamic_cast<const GEO_PrimVolume*>(prim);
    if (!vdb && !vol) {
        return " isn't a volume.";
    }
    if (vol) {
        vol->getRes(grid.count[0], grid.count[1], grid.count[2]);
    } else {
        // The active voxels' index range, exactly. (The primitive's bounding box reaches half a voxel past their
        // centers, to their outer faces, so rounding it to whole voxels gained one too many on each side.)
        const openvdb::CoordBBox active = vdb->getGrid().evalActiveVoxelBoundingBox();
        if (active.empty()) {
            return " is empty (it has no active voxels), so there's nothing to write.";
        }
        for (int a = 0; a < 3; ++a) {
            // One voxel more all round, so the outermost voxels are outside what the volume holds
            grid.lo[a] = active.min()[a] - 1;
            grid.count[a] = active.max()[a] - active.min()[a] + 3;
        }
    }
    if (grid.count[0] < 1 || grid.count[1] < 1 || grid.count[2] < 1) {
        return " has no voxels, so there's nothing to write.";
    }

    const int* lo = grid.lo;
    const int* count = grid.count;
    grid.origin = voxelPosition(prim, lo[0], lo[1], lo[2]);
    for (int a = 0; a < 3; ++a) {
        int end[3] = {lo[0], lo[1], lo[2]};
        UT_Vector3D step;
        if (count[a] > 1) {
            end[a] = lo[a] + count[a] - 1;
            step = (voxelPosition(prim, end[0], end[1], end[2]) - grid.origin) / static_cast<double>(count[a] - 1);
        } else {
            end[a] = lo[a] + 1;
            step = voxelPosition(prim, end[0], end[1], end[2]) - grid.origin;
        }
        for (int c = 0; c < 3; ++c) {
            grid.axes(a, c) = step[c];
        }
    }
    grid.voxelSize = 1e300;
    for (int r = 0; r < 3; ++r) {
        grid.voxelSize = std::min(grid.voxelSize,
                                  UT_Vector3D(grid.axes(r, 0), grid.axes(r, 1), grid.axes(r, 2)).length());
    }
    if (std::abs(grid.axes.determinant()) < 1e-30 || grid.voxelSize <= 0.0) {
        return " has a transform that flattens it, so its voxels can't be written.";
    }
    const int far[3] = {lo[0] + count[0] - 1, lo[1] + count[1] - 1, lo[2] + count[2] - 1};
    const int mid[3] = {lo[0] + count[0] / 2, lo[1] + count[1] / 2, lo[2] + count[2] / 2};
    const UT_Vector3D farPos = voxelPosition(prim, far[0], far[1], far[2]);
    // A thousandth of a voxel, or float rounding at these distances from the origin, whichever is larger
    const double tolerance = std::max(1e-3 * grid.voxelSize, 1e-5 * (grid.origin.length() + farPos.length()));
    auto offAffine = [&](const int idx[3], const UT_Vector3D& actual) {
        const UT_Vector3D offset(idx[0] - lo[0], idx[1] - lo[1], idx[2] - lo[2]);
        return (actual - (grid.origin + offset * grid.axes)).length() > tolerance;
    };
    if (offAffine(far, farPos) || offAffine(mid, voxelPosition(prim, mid[0], mid[1], mid[2]))) {
        return " has voxels that aren't evenly spaced (a frustum or other non-linear transform), which a 3mf image "
            "stack can't describe. Resample it first, e.g. with a VDB Resample SOP.";
    }
    return "";
}

//
// The image stack's UVW coordinates to object coordinates for a grid: position = (u, v, w, 1) * matrix, with u
// from 0 to 1 across all count[0] voxels, outer edge to outer edge (so voxel i's center is at (i + 0.5) / count),
// and so on. The 3mf transforms (level set, color) are its inverse.
//
static UT_Matrix4D
stackToObject(const VoxelGrid& grid) {
    UT_Matrix4D m;
    m.identity();
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            m(r, c) = grid.axes(r, c) * grid.count[r];
        }
    }
    for (int c = 0; c < 3; ++c) {
        m(3, c) = grid.origin[c] - 0.5 * (grid.axes(0, c) + grid.axes(1, c) + grid.axes(2, c));
    }
    return m;
}

// Whether two grids hold the same voxels (for the three volumes of a color)
static bool
sameVoxelGrid(const VoxelGrid& a, const VoxelGrid& b) {
    for (int i = 0; i < 3; ++i) {
        if (a.count[i] != b.count[i]) {
            return false;
        }
    }
    const double tolerance = 1e-3 * a.voxelSize;
    if ((a.origin - b.origin).length() > tolerance) {
        return false;
    }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (std::abs(a.axes(r, c) - b.axes(r, c)) * a.count[r] > tolerance) {
                return false;
            }
        }
    }
    return true;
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
// Get a timestamp accurate enough for millisecond measurements.
//
//std::chrono::time_point<std::chrono::system_clock>
auto
generateTimestamp() {
    auto now = std::chrono::high_resolution_clock::now();
    return now;
}


//
// Get a time string to use for filename uniqueness and putting in 3mf headers. Include milliseconds
// which complicates things here a bit.
//
std::string
generateTimestampString() {
    using namespace std::chrono;

    // Get time in a way that can be formatted as a string
    auto now = system_clock::now();
    // Total duration since the epoch for this time stamp
    auto duration_since_epoch = now.time_since_epoch();
    // Turn this into milliseconds since epoch
    auto ms_total = duration_cast<milliseconds>(duration_since_epoch).count();
    // Total seconds since epoch
    std::time_t tt = system_clock::to_time_t(now);
    // Fractional milliseconds remaining after removing full seconds (tt is in xeconds)
    long ms_remainder = ms_total - (static_cast<long>(tt) * 1000);
    // For clean clocks, this should always be true, but... Make sure remainder is between 0 and 999
    ms_remainder = std::max(0L, ms_remainder);
    ms_remainder = std::min(999L, ms_remainder);
    // localtime is non-reentrant
    std::tm tm = *std::localtime(&tt);
    std::stringstream st;
    //st << std::put_time(&tm, "%Y-%m-%d_%H:%M:%S");
    st << std::put_time(&tm, "%Y-%m-%d_%H-%M-%S"); // Cannot use : for compatibility on Windows systems
    // Append milliseconds
    //st << ":";
    st << "-"; // No : for compatibility on windows systems
    st << std::setfill('0') << std::setw(3) << ms_remainder;

    return st.str();
}


//
// The current local time as an ISO 8601 date and time with its offset from UTC, e.g.
// 2026-11-29T17:14:05-08:00, for the ModificationDate metadata. (generateTimestampString() is for file names,
// which can't hold ':'.) strftime's %z gives -0800, so the colon is added.
//
std::string
generateISOTimestamp() {
    std::time_t tt = std::time(nullptr);
    std::tm tm = *std::localtime(&tt);
    char buf[64];
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm) == 0) {
        return std::string();
    }
    std::string result(buf);
    char zone[16];
    if (std::strftime(zone, sizeof(zone), "%z", &tm) > 0) {
        std::string z(zone);
        if (z.size() == 5 && (z[0] == '+' || z[0] == '-')) {
            result += z.substr(0, 3) + ":" + z.substr(3, 2);
        }
    }
    return result;
}


//
// Clear and reset class data structures.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::clearData() {
    LOG_DEBUG(this->debug, "Entering clearData.");

    this->resourceId = INITIAL_ID; //MUST be > 1 so we can be use a lesser value for our object id
    this->objectId = INITIAL_ID - 1;
    this->colorgroupId = -1;
    this->primColorTextureGroupId = -1;
    this->hasFileTexture = false;
    this->colorType = ColorTypes::NONE;
    this->defaultColorResource = -1;
    this->defaultColorUsed = false;
    this->primTexts.clear();
    this->primTextGroup.clear();
    this->primTextDict.clear();
    this->primTextBaseDict.clear();
    this->primTextRewriteDict.clear();
    this->primColorDict.clear();
    this->colorsByGroup.clear();
    this->primTextCoords.clear();
    this->files_to_add.clear();
    this->modelOutput.clear();
    this->lastSaveErrors.clear();
    this->lastSaveWarnings.clear();
    this->packedHandles.clear();
    this->volumeSheets.clear();
    this->fieldParts.clear();
    this->volumeDataIds.clear();
    this->propertyPrefixes.clear();
    this->colorgroupUsed = false;
    this->materialPos = std::string::npos;
    this->textureOutput.clear();
    this->baseColorGroupOutput.clear();
    this->colorgroupOutput.clear();
    this->baseMaterialOutput.clear();
    this->defaultColorOutput.clear();
    this->baseMaterials.clear();
    this->baseGroupId = -1;
    this->primBase.clear();
    this->allPrimsHaveBase = false;
    this->multiGroups.clear();
    this->primMulti.clear();
    this->primLayers.clear();
    this->layerColorGroupId = -1;
    this->layerColorOutput.clear();
    this->layerTextureOutput.clear();
    this->multiOutput.clear();

    return ErrorCode::SUCCESS;
}


//
// Create a copy of a string but in lower case
//
std::string
return_lower(std::string s /* a copy of the the string parameter */) {
    // std::transform applies a function (std::tolower) to a range of elements.
    // s.begin() and s.end() define the range (the entire string).
    // The result is written back to s.begin() (modifies the string in place).
    std::transform(s.begin(), s.end(), s.begin(),
        // Use a lambda function to wrap std::tolower
        // This is often needed to correctly handle overloads for std::tolower
        [](unsigned char c){ return std::tolower(c); }
    );
    return s;
}


//
// Clean up the tmp files. Don't report errors if we can't remove the files. They waste space, but
// the folder is timestamped so they won't conflict.
//
void
cleanupFiles(std::string tmpDir, bool leaveFiles) {
    
    std::error_code ec;

    if (leaveFiles) {
        return;
    }
    // This removes the directory and all its contents recursively.
    uintmax_t count = std::filesystem::remove_all(tmpDir, ec);
    /*
    if (ec) {
        // This catches permissions errors, or if the initial path didn't exist.
        std::cerr << "Error removing directory " << dirpath 
                  << " and contents: " << ec.message() << std::endl;
    }
    */
 }


//
// Read a file into a string. (Minizip doesn't read files directly.)
//
std::string
readFileToString(const std::string& filePath) {
    std::ifstream file(filePath, std::ios::in | std::ios::binary);
    if (!file) {
        std::cerr << "Error: Could not open source file: " << filePath << std::endl;
        return "";
    }
    // Read the file content efficiently
    std::stringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}


//
// For debugging, print the primTextCoords dictionary.
//
void
printPrimTextCoords(const std::unordered_map<int, std::array<int, 3>>& primTextCoords, bool debug) {
    if (primTextCoords.empty()) {
        LOG_DEBUG(debug, "primTextCoords is empty.");
        return;
    }
    {
        std::stringstream st;
        st << "--- primTextCoords Contents (Total Primitives: ";
        st << primTextCoords.size() << ") ---" << std::endl;

        for (const auto& pair : primTextCoords) {
            const int& key = pair.first;
            const std::array<int, 3>& coords = pair.second;

            st << "Primitive [" << std::setw(3) << key << "]: { ";
            for (const int& index : coords) {
                st << std::setw(4) << index << " ";
            }
            st << "}" << std::endl;
        }
        st << "-------------------------------------------------" << std::endl;
        LOG_DEBUG(debug, st.str());
    }
    return;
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
SOP_Save3mf::myConstructor(OP_Network *net, const char *name, OP_Operator *op)
{
    return new SOP_Save3mf(net, name, op);
}

// Class constructor
SOP_Save3mf::SOP_Save3mf(OP_Network *net, const char *name, OP_Operator *op)
    : SOP_Node(net, name, op), // Base class call
      saveGeometry(false)     // Inititalize std::atomic member
{
    // This SOP does not manually manage its data IDs
    mySopFlags.setManagesDataIDs(false);
}


//
// Class destructor
//
SOP_Save3mf::~SOP_Save3mf() {}


//
// Cooking SOP. The first time this is put down, nothing interesting happens. But a save callback will cause
// this sop to cook again, with a flag set to make it actually save the geometry.
//
OP_ERROR
SOP_Save3mf::cookMySop(OP_Context &context)
{
    fpreal t = context.getTime();
    UT_Console::initConsole();
    
    // We must lock our inputs before we try to access their geometry.
    // OP_AutoLockInputs will automatically unlock our inputs when we return.
    // NOTE: Don't call unlockInputs yourself when using this!
    OP_AutoLockInputs inputs(this);
    if (inputs.lock(context) >= UT_ERROR_ABORT) {
        return error();
    }
        
    int input_changed;
    duplicateChangedSource(/*input*/0, context, &input_changed);
    
    // Set up parameters. We at least need the debug for logging.
    this->debug = this->DEBUG(t);
    this->debugfiles = this->DEBUGFILES(t);
    this->flip = this->FLIP(t);
    this->usedShaderOverride = this->OVERRIDE(t);
    this->convertSRGB = this->CONVERTSRGB(t);
    this->timer = this->TIMER(t);
    this->MESH(this->mesh, t);
    this->FILENAME(this->filename, t);
    this->TITLE(this->title, t);
    this->DESCRIPTION(this->description, t);
    this->DESIGNER(this->designer, t);
    this->COPYRIGHT(this->copyright, t);
    this->LICENSETERMS(this->licenseterms, t);
    this->RATING(this->rating, t);
    this->CREATIONDATE(this->creationdate, t);
    this->splitObjects = this->SPLITOBJECTS(t);
    this->OBJECTATTRIB(this->objectAttrib, t);
    this->allowPacked = this->ALLOWPACKED(t);
    this->gatherVolumeEntries(t);
    this->volumeBitDepth = this->VOLUMEBITDEPTH(t);
    this->distanceRange = this->DISTANCERANGE(t);
    this->requireVolumetric = this->REQUIREVOLUMETRIC(t);
    this->MATERIALATTRIB(this->materialAttrib, t);

    LOG_DEBUG(this->debug, "Entering cookMySop");

    // If the incoming geometry carries string detail attributes named "out_filename",
    // "out_title", "out_description", "out_designer", "out_copyright", "out_licenseterms", "out_rating" or
    // "out_creationdate", and the matching parameters are empty, use the
    // attributes for the parameter values. This lets upstream nodes (e.g. a wrangle building a name from
    // other parameters) drive these fields dynamically without needing an expression that would re-cook
    // this node's own (already-locked) input chain. A parameter that isn't empty always wins, with a
    // warning, so it's clear the attribute was ignored.
    auto useDetailAttr = [&](const char *attrName, const char *parmLabel, std::string &value) -> bool {
        GA_ROHandleS attr(gdp, GA_ATTRIB_DETAIL, attrName);
        if (!attr.isValid()) {
            return false;
        }
        if (!value.empty()) {
            LOG_DEBUG(this->debug, attrName << " attr is valid but the " << parmLabel << " parameter is set.");
            std::string message = std::string(parmLabel) + " parameter is set, but an '" + attrName
                + "' detail attribute is also present on the input geometry; the parameter value will be "
                "used instead of the attribute.";
            addWarning(SOP_MESSAGE, message.c_str());
        } else {
            value = attr.get(GA_Offset(0)).toStdString();
            LOG_DEBUG(this->debug, "Using " << parmLabel << " from detail attribute " << attrName << ": " << value);
        }
        return true;
    };
    useDetailAttr("out_filename", "File Name", this->filename);
    // Mesh names are per object, so they come from the mesh_name primitive attribute instead (see
    // singleObjectName() and gatherObjects()). The out_mesh detail attribute of Save3mf 3.1 is gone.
    useDetailAttr("out_title", "Title", this->title);
    useDetailAttr("out_description", "Description", this->description);
    useDetailAttr("out_designer", "Designer", this->designer);
    useDetailAttr("out_copyright", "Copyright", this->copyright);
    useDetailAttr("out_licenseterms", "License Terms", this->licenseterms);
    useDetailAttr("out_rating", "Rating", this->rating);
    useDetailAttr("out_creationdate", "Creation Date", this->creationdate);

    this->start = generateTimestamp();
    this->timeString = generateTimestampString();
    this->t = t;

    // Atomically read the current state and set the flag to false (reset)
    // so we don't have two threads possibly trying to save the geometry
    // at the same time.
    bool shouldSave = this->saveGeometry.exchange(false); 

    if (!shouldSave) {
        // If we shouldn't save a geometry, the function exits, returning the cached geometry. Houdini clears a
        // node's messages at the start of every cook, so put back what the last save reported. A failed save's
        // errors come back as warnings: an error would stop this node passing its geometry on.
        this->showLastSaveMessages();
        LOG_DEBUG(this->debug, "Exiting cookMySop with no geometry to cook");
        return this->error();
    }
    LOG_DEBUG(this->debug, "Should save is " + std::to_string(shouldSave));
    LOG_DEBUG(this->debug, "We need to save the geometry into a 3mf file.");

    // Clear out data structures so they don't have crud from the last save.
    clearData();

    // Check if there's anything to save
    const OP_Node *const_input = this->getInput(0);
    if (!const_input) {
        std::cerr << "Error: Missing input." << std::endl;
        this->addError(UT_ERROR_FATAL, "No geometry input found.");
        return this->error();
    }

    // Set up our internal error reporting.
    SOP_Save3mf::ErrorCode myError = SOP_Save3mf::ErrorCode::SUCCESS;

    // We use the 3mf suffix. Check that the file name in the parameters is vaguely sensible.
    const std::string suffix = ".3mf";
    if (this->filename.empty()) {
        this->saveError("No file name given, so nothing was saved.");
        return this->error();
    }
    if (this->filename.length() < suffix.length() || (this->filename.rfind(suffix) != this->filename.length() - suffix.length())) {
        this->filename += suffix;
    }

    // The package's files are put together in a temp folder of their own, then zipped. Level sets write their
    // image sheets there while the model is built, so it's named now.
    this->tmpDir = (std::filesystem::temp_directory_path() / ("3mf_" + this->timeString)).string() + "/";

    if ((myError = this->buildModel(this->gdp)) != SOP_Save3mf::ErrorCode::SUCCESS) {
        LOG_DEBUG(this->debug, "buildModel() failed with error code " << static_cast<int>(myError));
        cleanupFiles(this->tmpDir, this->debugfiles); // image sheets written before the failure
        // Most failures put their own error on the node (and the console). Make sure there's always one, so a
        // failed save never looks like a successful one.
        if (this->lastSaveErrors.empty()) {
            this->saveError("Unable to build the 3mf model from the geometry; see the console for details.");
        }
        std::cerr << this->messagePrefix() << this->filename << " was not saved." << std::endl;
        return this->error();
    }

    // I think this is bogus at this point. We'll already have aborted if something has gone
    // wrong in our buildModel() function.
    if (this->error() >= UT_ERROR_ABORT) {
        return this->error(); // Same here XXX
    }

    // We've built the model (as an output string). Now save it to the file system.
    if ((myError = this->doOutput()) != SOP_Save3mf::ErrorCode::SUCCESS) {
        LOG_DEBUG(this->debug, "doOutput() failed with error code " << static_cast<int>(myError));
        if (this->lastSaveErrors.empty()) {
            this->saveError("Unable to write the 3mf file " + this->filename + "; see the console for details.");
        }
        std::cerr << this->messagePrefix() << this->filename << " was not saved." << std::endl;
        return this->error();
    }

    auto endTime = generateTimestamp();
    auto durationTime = endTime - this->start;
    auto duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(durationTime);
    long long total_ms = duration_ms.count();
    long long mins  = (total_ms / 60000);
    long long secs  = (total_ms % 60000) / 1000;
    long long msecs = (total_ms % 1000);

    LOG_DEBUG(this->debug, "\nCompleted cooking with no errors for mesh name " << this->mesh << " and filename " << this->filename);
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
// This is the callback from a button push to save a model as a 3mf file.
//
// Note that a callback requires a return value of 0 to indicate failure and 1 for success.
//
// In this callback we set flags to cause cookMySop to run and to recognize that this time it
// actually has to do something (i.e. save the geometry). All the work
// is essentially done by cookMySop.
//
// forceRecook() only marks the node as needing to cook; Houdini cooks it only when something
// asks for its geometry (the display or render flag, or a displayed node downstream). So we
// also cook it here ourselves. Otherwise pressing Save does nothing until the display flag is
// moved onto (or below) this node. Cooking here clears the dirty state, so a later cook caused
// by the flags doesn't save a second time; and cookMySop clears saveGeometry when it saves.
//
/*static*/ int
SOP_Save3mf::save(void *data, int index, fpreal t, const PRM_Template *tplate)
{
    // Get the node for this instance of the callback
    SOP_Save3mf *this_node = static_cast<SOP_Save3mf*>(data);

    if (this_node == nullptr) {
        std::cerr << "Error: Unable to retrieve node for this callback" << std::endl;
        return 0;
    }

    LOG_DEBUG(this_node->debug, "\nEntering save");

    this_node->saveGeometry = true; // So cookMySop knows to save the geometry.
    this_node->forceRecook(); // Mark the node as needing to cook
    LOG_DEBUG(this_node->debug, "Save geometry is " + std::to_string(this_node->saveGeometry));

    // Cook now, whatever the display and render flags are, so the file is written.
    OP_Context context(t);
    this_node->getCookedGeoHandle(context);

    LOG_DEBUG(this_node->debug, "Exiting save");

    return 1;
}


//
// Build the 3mf model from the Houdini geometry. To do this we run through the geometry and
// put the information in 3mf format into a long string, which we'll later push to the model.model
// file.
// With Split into Objects off, the input's primitives are a single 3mf object, as in earlier versions. With it
// on, they are divided into objects by the value of the Object Attribute, and each object gets its own build
// item. With Write Packed Primitives as Instances on, each distinct packed geometry is written once, as an object, and each
// packed primitive becomes a build item placing it. The colors and textures are written once, as resources all
// the objects share.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::buildModel(const GU_Detail* input) {

    SOP_Save3mf::ErrorCode myError = SOP_Save3mf::ErrorCode::SUCCESS;

    // Volumes (VDBs and Houdini volumes) are written separately, as level set objects, so the rest of this works
    // on a copy of the input without them (a volume primitive has a point of its own, which would otherwise be
    // written as a stray mesh vertex). Without volumes, the input is used as it is.
    std::vector<LevelSetPart> levelsets;
    std::vector<GA_Offset> volumePrims;
    if ((myError = this->gatherVolumes(input, levelsets, volumePrims)) != SOP_Save3mf::ErrorCode::SUCCESS) {
        return myError;
    }
    GU_Detail withoutVolumes;
    const GU_Detail* gdp = input;
    if (!volumePrims.empty()) {
        withoutVolumes.duplicate(*input);
        std::vector<GA_Offset> copies; // found again in the copy, rather than assuming it has the same offsets
        for (GA_Iterator it(withoutVolumes.getPrimitiveRange()); !it.atEnd(); ++it) {
            if (isVolumePrimitive(withoutVolumes.getPrimitive(*it))) {
                copies.push_back(*it);
            }
        }
        for (GA_Offset off : copies) {
            withoutVolumes.destroyPrimitiveOffset(off, true); // and its point
        }
        gdp = &withoutVolumes;
    }

    bool hasPacked = false;
    for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
        if (GU_PrimPacked::isPackedPrimitive(gdp->getPrimitive(*it)->getTypeDef())) {
            hasPacked = true;
            break;
        }
    }

    // geo is what the colors, textures and meshes are written from: the input itself, or with packed
    // primitives, a detail holding the input's own primitives and those of each distinct packed geometry.
    const GU_Detail* geo = gdp;
    GU_Detail work;
    std::vector<GA_Offset> topPrims;            // the input's own (unpacked) primitives, in geo
    std::vector<ObjectPart> parts;              // topPrims divided into objects (Split into Objects)
    int topId = 0;                              // id for topPrims as one object (0 = automatic)
    std::string topName;                        // name for topPrims as one object
    std::vector<PackedGeo> geos;                // distinct packed geometries
    std::vector<PackedPlacement> placements;    // the input's packed primitives

    if (hasPacked && this->allowPacked) {
        if ((myError = this->gatherPacked(gdp, work, topPrims, parts, topId, topName, geos, placements))
            != SOP_Save3mf::ErrorCode::SUCCESS) {
            return myError;
        }
        geo = &work;
    } else {
        // Check the primitives before writing anything, so a problem gets a clear error on the node.
        // (This is also where packed input without Write Packed Primitives as Instances stops.)
        if ((myError = this->checkPrimitives(gdp, "")) != SOP_Save3mf::ErrorCode::SUCCESS) {
            return myError;
        }
        topPrims = allPrims(gdp);
        // Object ids from the Object Attribute must be 1 or greater.
        if ((myError = this->checkObjectIds(gdp, topPrims, "")) != SOP_Save3mf::ErrorCode::SUCCESS) {
            return myError;
        }
        if (this->splitObjects) {
            if ((myError = this->gatherObjects(gdp, topPrims, parts)) != SOP_Save3mf::ErrorCode::SUCCESS) {
                return myError;
            }
        }
        if (parts.empty()) {
            topId = this->singleObjectId(gdp, topPrims, "");
            topName = this->singleObjectName(gdp, topPrims, "");
        }
    }

    // Ids given by the Object Attribute must be unique: 3mf ids identify one resource each.
    {
        std::map<int, std::string> taken;
        auto claim = [&](int id, const std::string& what) -> bool {
            if (id <= 0) {
                return true;
            }
            auto found = taken.find(id);
            if (found != taken.end()) {
                this->saveError("Object id " + std::to_string(id) + " (from the '" + this->objectAttrib
                    + "' attribute) is used by both " + found->second + " and " + what
                    + ", but 3mf object ids must be unique.");
                return false;
            }
            taken[id] = what;
            return true;
        };
        for (const ObjectPart &part : parts) {
            if (!claim(part.fileId, "an object of the input")) {
                return ErrorCode::BAD_GEO;
            }
        }
        if (parts.empty() && !topPrims.empty() && !claim(topId, "the input's own primitives")) {
            return ErrorCode::BAD_GEO;
        }
        for (const PackedGeo &g : geos) {
            if (!claim(g.fileId, "a packed geometry")) {
                return ErrorCode::BAD_GEO;
            }
        }
        for (const LevelSetPart &ls : levelsets) {
            if (!claim(ls.fileId, "the level set volume '" + ls.volumeName + "'")) {
                return ErrorCode::BAD_GEO;
            }
        }
        // Number every other resource after the largest id given.
        for (const auto &entry : taken) {
            if (entry.first >= this->resourceId) {
                this->resourceId = entry.first + 1;
            }
        }
    }
    // The input as one object: its own id, or the usual fixed id when there are no packed geometries (so files
    // without them come out as before), or else the next free id, which can't clash with theirs.
    if (topId > 0) {
        this->objectId = topId;
    } else if (!geos.empty()) {
        this->objectId = 0; // assigned below
    } else if (this->objectId >= this->resourceId) {
        this->resourceId = this->objectId + 1;
    }

    // Set up the remaining header information and push it to the string with writeHeader().
    // So far we implement the material extension but not the boolean extension.
    // The production extension seems to be necessary for the UUIDs the spec requests.
    // writeHeader() initiates the model info pushed to our 3mf string modelOutput with
    // the <model> keyword.
    // Level sets need the Volumetric Extension marked as required; color, materials and properties alone don't
    // (Volumetric Extension, 1): a program that doesn't know the extension can still print the meshes, just without
    // them. A property marked required is part of the design, though, so then the extension is marked required too:
    // a program that doesn't know it then refuses the file instead of printing it without the property. So does
    // any volume data with Require Volumetric Extension on, for parts that don't work without it.
    bool requireExtension = this->requireVolumetric && !this->fieldParts.empty();
    for (const FieldPart &part : this->fieldParts) {
        requireExtension = requireExtension || (part.role == VolumeRole::PROPERTY && part.propertyRequired);
    }
    this->writeHeader(true, false, true, !levelsets.empty() || !this->fieldParts.empty(),
                      !levelsets.empty() || requireExtension);

    // The beginning of the actual model section in 3mf.
    this->modelOutput.append("<resources>\n");
    // The textures, colors, base materials and multiproperties go here, but are written into strings of their own
    // and put in only once the meshes are written, when it's known which of them are used (see below)
    this->materialPos = this->modelOutput.size();

    // We go through the model gathering texture information so that it can be written to
    // the front part of the 3mf file. We check for textures before colors in
    // case of base color textures, which we just treat as colors.
    if ((myError = this->saveTextures(geo)) != SOP_Save3mf::ErrorCode::SUCCESS) {
        if (this->lastSaveErrors.empty()) {
            this->saveError("Unable to gather the geometry's textures; see the console for details.");
        }
        return ErrorCode::BAD_GEO;
    }

    // Now gather color information.
    if ((myError = this->saveColors(geo)) != SOP_Save3mf::ErrorCode::SUCCESS) {
        if (this->lastSaveErrors.empty()) {
            this->saveError("Unable to gather the geometry's colors; see the console for details.");
        }
        return ErrorCode::BAD_GEO;
    }

    // Layers from the layers attributes: their colorgroup and texture2dgroups, and each triangle's stack
    if ((myError = this->saveLayers(geo)) != SOP_Save3mf::ErrorCode::SUCCESS) {
        if (this->lastSaveErrors.empty()) {
            this->saveError("Unable to gather the geometry's layers; see the console for details.");
        }
        return ErrorCode::BAD_GEO;
    }

    // Base materials, then the multiproperties for stacks of layers, over a material or not. They refer to the
    // color and texture groups, so they come after them.
    if ((myError = this->saveBaseMaterials(geo)) != SOP_Save3mf::ErrorCode::SUCCESS) {
        return myError;
    }
    if ((myError = this->saveMultiproperties(geo)) != SOP_Save3mf::ErrorCode::SUCCESS) {
        return myError;
    }

    // Create a default color group and color if needed.
    this->defaultColor(geo);

    // The image stacks of colors, properties and materials, before the volume data and objects that refer to them
    for (FieldPart &part : this->fieldParts) {
        if ((myError = this->writeFieldVolume(input, part)) != ErrorCode::SUCCESS) {
            return myError;
        }
    }

    // Now we collect the actual geometry information. Objects come after the color and texture
    // resources they refer to. items: the build items, as object id and transform.
    std::vector<std::pair<int, std::string>> items;
    if (!topPrims.empty() && parts.empty()) {
        if (this->objectId <= 0) {
            this->objectId = this->resourceId++;
        }
        LOG_DEBUG(this->debug, "Writing mesh to " + topName);
        // Without packed primitives, the whole input as in earlier versions (prims null: every point).
        const std::vector<GA_Offset>* which = (geo == gdp) ? nullptr : &topPrims;
        if (this->write3mfObjectMesh(geo, this->objectId, topName, which, nullptr, true) != ErrorCode::SUCCESS) {
            if (this->lastSaveErrors.empty()) {
                this->saveError("Unable to write out the object's mesh; see the console for details.");
            }
            return ErrorCode::BAD_GEO;
        }
        items.push_back({this->objectId, SOP_Save3mf::TRANSFORM_TRIVIAL});
    }
    for (const ObjectPart &part : parts) {
        // An object keeps the id from its attribute if it has one; otherwise it takes the next free
        // resource id, after the colors and textures.
        int thisObjectId = part.fileId;
        if (thisObjectId <= 0) {
            thisObjectId = this->resourceId++;
        }
        LOG_DEBUG(this->debug, "Writing object " << thisObjectId << " (" << part.name << ") with "
            << part.prims.size() << " primitives");
        if (this->write3mfObjectMesh(geo, thisObjectId, part.name, &part.prims, nullptr, true) != ErrorCode::SUCCESS) {
            if (this->lastSaveErrors.empty()) {
                this->saveError("Unable to write out the mesh for object " + std::to_string(thisObjectId)
                    + "; see the console for details.");
            }
            return ErrorCode::BAD_GEO;
        }
        items.push_back({thisObjectId, SOP_Save3mf::TRANSFORM_TRIVIAL});
    }
    for (const PackedPlacement &placement : placements) {
        if (placement.xform.determinant() < 0) {
            int bakedId = 0;
            if ((myError = this->writeMirrored(geo, geos, placement, bakedId)) != ErrorCode::SUCCESS) {
                return myError;
            }
            if (bakedId > 0) {
                items.push_back({bakedId, SOP_Save3mf::TRANSFORM_TRIVIAL});
            }
            continue;
        }
        if ((myError = this->writePackedGeo(geo, geos, placement.geo)) != ErrorCode::SUCCESS) {
            return myError;
        }
        if (geos[placement.geo].objId > 0) {
            items.push_back({geos[placement.geo].objId, transformString(placement.xform)});
        }
    }
    // Level sets, after the meshes. Each is placed where its volume is: the level set's own transform maps the
    // object's coordinates onto the volume's voxels, so its build item needs no transform.
    for (const LevelSetPart &part : levelsets) {
        int levelSetId = 0;
        if ((myError = this->writeLevelSet(input, part, levelSetId)) != ErrorCode::SUCCESS) {
            return myError;
        }
        items.push_back({levelSetId, SOP_Save3mf::TRANSFORM_TRIVIAL});
    }
    // Volume data only applies to objects in the input's own coordinates: an instanced (packed) object's mesh is
    // in the packed geometry's coordinates, and every placement of it shares one mesh.
    for (const FieldPart &part : this->fieldParts) {
        if (part.used) {
            continue;
        }
        const std::string which = (part.role == VolumeRole::COLOR) ? "color" : (part.role == VolumeRole::MATERIAL)
            ? "material" : "property";
        const std::string volume = "The " + which + " volume '" + part.volumeName + "'";
        if (part.fileId > 0) {
            bool packed = false;
            for (const PackedGeo &g : geos) {
                packed = packed || g.fileId == part.fileId;
            }
            this->saveWarning(volume + " applies to object " + std::to_string(part.fileId)
                + (packed ? std::string(", which is an instanced (packed) object. Volume data can only be written "
                    "for objects that aren't packed, so it wasn't used.")
                          : std::string(", but there's no such object (mesh or level set), so it wasn't used.")));
        } else {
            this->saveWarning(volume + " applies to every object (object id 0), but every object it could apply "
                "to has its own, or there are none (meshes not inside packed primitives, or level sets), so it "
                "wasn't used.");
        }
    }
    if (!this->fieldParts.empty() && !geos.empty()) {
        this->saveWarning("Volume data (color, materials, properties) isn't written for instanced (packed) objects, "
            "since every placement of an instance shares one mesh. Unpack them to give them volume data.");
    }
    if (items.empty()) {
        this->saveError("There's no geometry to save.");
        return ErrorCode::BAD_GEO;
    }

    // The textures, colors, base materials and multiproperties, at the start of <resources>, before everything that
    // refers to them. Color groups nothing refers to are left out, so the file doesn't look as if it has colors
    // (Read3mf would color every triangle from them):
    // - The colorgroup of Cd, where no triangle uses it: with base materials, triangles whose color is their
    //   material's display color are written with the material alone (e.g. a file read with Read3mf and saved
    //   back), and triangles with layers, textures or shader base colors don't use Cd.
    // - The default color group, if every mesh has volume data and no color of its own.
    {
        std::string material = this->textureOutput + this->layerTextureOutput + this->baseColorGroupOutput;
        if (this->colorgroupUsed) {
            material += this->colorgroupOutput;
        }
        material += this->layerColorOutput + this->baseMaterialOutput + this->multiOutput;
        if (this->defaultColorUsed) {
            material += this->defaultColorOutput;
        }
        this->modelOutput.insert(this->materialPos, material);
    }

    // End of the model information
    this->modelOutput.append("</resources>\n");

    // Write the build items -- build transforms, etc. Every object to print must be placed by an item, or
    // it is ignored when the file is read back in.
    LOG_DEBUG(this->debug, "Writing " << items.size() << " build items");
    std::string uuid_str = generatePseudoUUID();
    this->modelOutput.append("<build p:UUID=\"" + uuid_str + "\">\n");
    for (const auto &item : items) {
        this->writeItem(item.first, item.second);
    }

    // End of the build info and the whole model string.
    this->modelOutput.append("</build>\n");
    this->modelOutput.append("</model>\n");

    return ErrorCode::SUCCESS;
}


//
// Gather the actual geometry to write out as vertices and triangles. This is
// also where properties are assigned to triangles, since that's part of the mesh info.
// This all gets appended to the main modelOutput string. If a face doesn't have color or
// texture, we assign to it the default object-level property which I've chosen to have be a
// colorgroup (and not something else like a texture). We also do that if the model uses
// detail color. Doing it this way takes up more space in the output 3mf file -- we could
// avoid writing out the color for a triangle, for instance, and just let it default to
// the object-level property. But I've seen some software not handle that well,
// so I waste space and try to make it very clear here. We just use a "myId" of 1, as we
// do with write3mfItem().
//
// The flow in this routine gives texture priority over color if a triangle has both.
// We do not attempt to do any blending of properties as seen in Houdini (yet).
//
// The object gets the id objId and the name objName. If prims is null the object holds every point and
// primitive of the input, as in earlier versions; otherwise it holds just those primitives and the points
// they use, renumbered from 0 since each 3mf object numbers its own vertices. Colors and texture
// coordinates are looked up by the primitive's index in the whole input, so they need no renumbering.
//
// With volumeData, the mesh refers to the volume data (color, materials, properties) for its object id, if there is
// any (volumeDataFor(), which writes it first). Such a mesh whose triangles have no color of their own (no Cd, no
// textures) gets no pid at all, on the object or its triangles: the default white color would otherwise be a
// surface property, which the Volumetric Extension lets override the volume data in a thin layer at the surface.
//
// If xform is given, the points are written transformed by it (used for mirrored packed instances, which are
// written as objects of their own). A transform with a negative determinant turns the mesh inside out, so
// then the winding is reversed as well.
//
// Note that what 3mf calls vertices are Houdini points.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::write3mfObjectMesh(const GU_Detail* gdp, int objId, const std::string& objName,
    const std::vector<GA_Offset>* prims, const UT_Matrix4D* xform, bool volumeData) {
    LOG_DEBUG(this->debug, "Entering write3mfObjectMesh");

    // The winding to write: Flip Normals, reversed again for a mirroring transform. Texture coordinate
    // indices were recorded in Flip Normals order (saveTextures), so they're swapped when this differs.
    const bool mirrored = (xform != nullptr && xform->determinant() < 0);
    const bool flipWinding = mirrored ? !this->flip : this->flip;
    //printPrimTextCoords(this->primTextCoords, this->debug);

    // For a subset of the primitives: the points they use, in index order, and each one's new number.
    std::vector<GA_Index> usedPoints;
    std::unordered_map<GA_Index, int> localIndex;
    if (prims != nullptr) {
        for (GA_Offset primOffset : *prims) {
            const GA_Primitive *primPtr = gdp->getPrimitive(primOffset);
            for (GA_Size v = 0; v < primPtr->getVertexCount(); ++v) {
                GA_Index ptIndex = primPtr->getPointIndex(v);
                if (localIndex.find(ptIndex) == localIndex.end()) {
                    localIndex[ptIndex] = -1; // Numbered below, once they're sorted
                    usedPoints.push_back(ptIndex);
                }
            }
        }
        std::sort(usedPoints.begin(), usedPoints.end());
        for (size_t i = 0; i < usedPoints.size(); ++i) {
            localIndex[usedPoints[i]] = static_cast<int>(i);
        }
    }
    // The number a point has in this object's vertex list
    auto vertexNumber = [&](GA_Index ptIndex) -> int {
        return (prims == nullptr) ? static_cast<int>(ptIndex) : localIndex[ptIndex];
    };

    // Volume data, for an object in the input's own coordinates (volumeData) that volumes apply to. Written before
    // the object, since it may write the volume data.
    const int volumeDataId = volumeData ? this->volumeDataFor(objId) : 0;

    // The primitives to write: all of them, or the given ones
    std::vector<GA_Offset> allPrims;
    if (prims == nullptr) {
        for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
            allPrims.push_back(*it);
        }
    }
    const std::vector<GA_Offset> &primList = (prims == nullptr) ? allPrims : *prims;
    LOG_DEBUG(this->debug, "In write we have " << primList.size() << " primitives.");

    // Base materials (see saveBaseMaterials()). An object with a material on any triangle needs one on every
    // triangle: 3mf would give the others the object's default, which would be a guess. Its default property is
    // its most common material among the triangles written with a material alone, so those need no pid of their own.
    bool useMaterials = false;
    int objectBase = -1;
    if (!this->baseMaterials.empty() && !primList.empty()) {
        size_t without = 0;
        std::map<int, size_t> count;
        for (GA_Offset off : primList) {
            const GA_Index i = gdp->primitiveIndex(off);
            const int b = (i < static_cast<GA_Index>(this->primBase.size())) ? this->primBase[i] : -1;
            if (b < 0) {
                ++without;
            } else if (this->primMulti.find(static_cast<int>(i)) == this->primMulti.end()) {
                ++count[b];
            }
        }
        if (without < primList.size()) {
            if (without > 0) {
                std::string which = objName.empty() ? ("Object " + std::to_string(objId))
                                                    : ("Object '" + objName + "' (id " + std::to_string(objId) + ")");
                this->saveError(which + " has " + std::to_string(without) + " triangle(s) with no '"
                    + this->materialAttrib + "' value, while its other triangles have one. In 3mf, an object with "
                    "a base material on any triangle needs one on every triangle. Give those triangles a material, "
                    "or make them an object of their own (Split into Objects).");
                return ErrorCode::BAD_GEO;
            }
            useMaterials = true;
            objectBase = this->primBase[gdp->primitiveIndex(primList.front())];
            size_t best = 0;
            for (const auto &c : count) {
                if (c.second > best) {
                    best = c.second;
                    objectBase = c.first;
                }
            }
        }
    }

    // A mesh with volume data and no surface property of its own (no color, texture or base material) gets no pid,
    // so no default color covers its volume data at the surface. A base material is a surface property, so a mesh
    // with materials names its material as usual.
    const bool noSurfaceProperty = !useMaterials && volumeDataId > 0 && this->colorType == ColorTypes::NONE
                                   && !this->hasFileTexture && this->primColorDict.empty()
                                   && this->primMulti.empty();

    // First add the object string with default property info
    std::string uuid_str = generatePseudoUUID();
    this->modelOutput.append("<object id=\"" + std::to_string(objId));
    this->modelOutput.append("\"" + nameAttribute(objName) + " type=\"model\"");
    if (useMaterials) {
        this->modelOutput.append(" pid=\"" + std::to_string(this->baseGroupId) + "\" pindex=\""
            + std::to_string(objectBase) + "\"");
    } else if (!noSurfaceProperty) {
        this->modelOutput.append(" pid=\"" + std::to_string(this->defaultColorResource) + "\" pindex=\"0\"");
        this->defaultColorUsed = true;
        if (this->defaultColorResource == this->colorgroupId) {
            this->colorgroupUsed = true;
        }
    }
    this->modelOutput.append(" p:UUID=\"" + uuid_str + "\">\n");

    if (volumeDataId > 0) {
        this->modelOutput.append(" <mesh v:volumeid=\"" + std::to_string(volumeDataId) + "\">\n");
    } else {
        this->modelOutput.append(" <mesh>\n");
    }

    // write all the vertices (that's in 3mf lingo. They are points in Houdini lingo)
    this->modelOutput.append("  <vertices>\n");

    auto writeVertex = [&](GA_Offset ptOffset) {
        UT_Vector3D pos(gdp->getPos3(ptOffset));
        if (xform != nullptr) {
            pos = pos * (*xform);
        }
        std::stringstream st;
        st << "    <vertex x=\"" << std::setw(3) << pos[0] << "\"";
        st << " y=\"" << std::setw(3) << pos[1] << "\"";
        st << " z=\"" << std::setw(3) << pos[2] << "\"/>\n";
        this->modelOutput.append(st.str());
    };
    if (prims == nullptr) {
        LOG_DEBUG(this->debug, "There are " + std::to_string(gdp->getNumPoints()) + " vertices");
        for (GA_Iterator it(gdp->getPointRange()); !it.atEnd(); ++it) {
            writeVertex(*it);
        }
    } else {
        LOG_DEBUG(this->debug, "There are " + std::to_string(usedPoints.size()) + " vertices in this object");
        for (GA_Index ptIndex : usedPoints) {
            writeVertex(gdp->pointOffset(ptIndex));
        }
    }

    this->modelOutput.append("  </vertices>\n");

    // write all the triangles
    this->modelOutput.append("  <triangles>\n");

    //printPrimTextCoords(this->primTextCoords, this->debug);
    for (GA_Offset primOffset : primList) {
      const GA_Primitive *primPtr = gdp->getPrimitive(primOffset);
      GA_Index primIndex = gdp->primitiveIndex(primOffset);

        std::stringstream st;
        LOG_DEBUG(false, "We're looking at prim with index " + std::to_string(primIndex));

        GA_Size numVerts = primPtr->getVertexCount();
        if (numVerts != 3) {
            LOG_DEBUG(this->debug, "Error: Primitives MUST be triangles.");
            std::cerr << "Error: Primitives MUST be triangles." << std::endl;
            return ErrorCode::BAD_GEO;
        }
        LOG_DEBUG(false, std::string("We got ") + std::to_string(numVerts) + std::string(" vertices for this prim"));
        std::array<int, 3> myPoints;
        myPoints[1] = vertexNumber(primPtr->getPointIndex(1));
        if (flipWinding) {
            myPoints[0] = vertexNumber(primPtr->getPointIndex(2));
            myPoints[2] = vertexNumber(primPtr->getPointIndex(0));
        } else {
            myPoints[0] = vertexNumber(primPtr->getPointIndex(0));
            myPoints[2] = vertexNumber(primPtr->getPointIndex(2));
        }
        LOG_DEBUG(false, "    My points in order are " + std::to_string(myPoints[0]) + ", "
            + std::to_string(myPoints[1]) + ", " + std::to_string(myPoints[2]));
        
        // With base materials: multiproperties for a triangle with something over its material (layers, a color of
        // its own, or a file texture; see saveMultiproperties()), otherwise the material, with no pid if it's the
        // object's default. (Base materials MUST NOT form gradients, so p1 alone.)
        if (useMaterials) {
            st << "    <triangle v1=\"" << myPoints[0] << "\" v2=\"" << myPoints[1] << "\" v3=\"" << myPoints[2] << "\"";
            auto multi = this->primMulti.find(static_cast<int>(primIndex));
            if (multi != this->primMulti.end()) {
                int m1 = multi->second[1];
                int m3 = multi->second[3];
                if (flipWinding) {
                    std::swap(m1, m3);
                }
                st << " pid=\"" << multi->second[0] << "\" p1=\"" << m1 << "\" p2=\"" << multi->second[2]
                   << "\" p3=\"" << m3 << "\"";
            } else if (this->primBase[primIndex] != objectBase) {
                st << " pid=\"" << this->baseGroupId << "\" p1=\"" << this->primBase[primIndex] << "\"";
            }
            st << "/>\n";
            this->modelOutput.append(st.str());
            continue;
        }

        // A stack of layers (the layers attribute): multiproperties, or a single layer's group (saveMultiproperties())
        if (auto multi = this->primMulti.find(static_cast<int>(primIndex)); multi != this->primMulti.end()) {
            int m1 = multi->second[1];
            int m3 = multi->second[3];
            if (flipWinding) {
                std::swap(m1, m3);
            }
            st << "    <triangle v1=\"" << myPoints[0] << "\" v2=\"" << myPoints[1] << "\" v3=\"" << myPoints[2]
               << "\" pid=\"" << multi->second[0] << "\" p1=\"" << m1 << "\" p2=\"" << multi->second[2]
               << "\" p3=\"" << m3 << "\"/>\n";
            this->modelOutput.append(st.str());
            continue;
        }

        // Does this primitive have texture?
        if (this->hasFileTexture && this->primTexts[primIndex] >= 0) {
            int textGroupId = this->primTextGroup[primIndex];
            //LOG_DEBUG(this->debug, std::string("For PRIM ") + std::to_string(primIndex) + std::string(" with textGroupID ")
                //+ std::to_string(textGroupId) + std::string(" we have indices ")
                //+ std::to_string(primTextCoords[primIndex][0]) + std::string(" ")
                //+ std::to_string(primTextCoords[primIndex][1]) + std::string(" ")
                //+ std::to_string(primTextCoords[primIndex][2]));
            std::array<int, 3> textCoordIndices = this->primTextCoords[primIndex];
            if (mirrored) {
                std::swap(textCoordIndices[0], textCoordIndices[2]); // see flipWinding above
            }
            st << "    <triangle v1=\"" << std::to_string(myPoints[0]) << "\" v2=\""
                << std::to_string(myPoints[1]) + "\" v3=\"" << std::to_string(myPoints[2])
                << "\" pid=\"" << std::to_string(textGroupId)
                << "\" p1=\"" << std::to_string(textCoordIndices[0])
                << "\" p2=\"" << std::to_string(textCoordIndices[1])
                << "\" p3=\"" << std::to_string(textCoordIndices[2])
                << "\"/>\n";
        // Check if the prim number is in the primColorDict. Set this up with the base color
        // texture group.
        } else if (auto pt = this->primColorDict.find(primIndex);
            pt != this->primColorDict.end()) {
            int index = pt->second.index;
            st << "    <triangle v1=\"" << std::to_string(myPoints[0]) << "\" v2=\""
                << std::to_string(myPoints[1]) + "\" v3=\"" << std::to_string(myPoints[2])
                << "\" pid=\"" << std::to_string(this->primColorTextureGroupId)
                << "\" p1=\"" << std::to_string(index) << "\"/>\n";
        } else {
            // Remember that in 3mf, points and vertices are the same thing
            if (this->colorType != ColorTypes::NONE) {
                this->colorgroupUsed = true; // every case below but NONE refers to colorgroupId
            }
            switch (this->colorType) {
            // Using point color in Houdini. There will be one color per point in the color group.
            case ColorTypes::POINT:
                {
                    int i1 = getColorIndex(this->colorsByGroup[this->colorgroupId], primIndex, 0);
                    int i2 = getColorIndex(this->colorsByGroup[this->colorgroupId], primIndex, 1);
                    int i3 = getColorIndex(this->colorsByGroup[this->colorgroupId], primIndex, 2);
                    if (flipWinding) {
                        int tmp = i1;
                        i1 = i3;
                        i3 = tmp;
                    }
                    if (i1 == -1 || i2 == -1 || i3 == -1) {
                        std::cerr << "Error: No recorded color for a point with color." << std::endl;
                        return ErrorCode::BAD_GEO;
                    }
                    LOG_DEBUG(this->debug, "Got colorgroup indices " << i1 << ", " << i2 << ", and " << i3);
                    st << "    <triangle v1=\"" << std::to_string(myPoints[0]) << "\" v2=\""
                    << std::to_string(myPoints[1]) + "\" v3=\""
                    << std::to_string(myPoints[2]) << "\" pid=\""
                    << std::to_string(this->colorgroupId)
                    << "\" p1=\"" << std::to_string(i1) << "\" p2=\""
                    << std::to_string(i2) << "\" p3=\"" << std::to_string(i3) << "\"/>\n";
                    break;
                }
            // Using vertex color. There will be one color per vertex in the color group.
            case ColorTypes::VERTEX:
                {
                    int i1 = getColorIndex(this->colorsByGroup[this->colorgroupId], primIndex, 0);
                    int i2 = getColorIndex(this->colorsByGroup[this->colorgroupId], primIndex, 1);
                    int i3 = getColorIndex(this->colorsByGroup[this->colorgroupId], primIndex, 2);
                    if (flipWinding) {
                        int tmp = i1;
                        i1 = i3;
                        i3 = tmp;
                    }
                    if (i1 == -1 || i2 == -1 || i3 == -1) {
                        std::cerr << "Error: No recorded color for a point with color." << std::endl;
                        return ErrorCode::BAD_GEO;
                    }
                    LOG_DEBUG(this->debug, "Got colorgroup indices " << i1 << ", " << i2 << ", and " << i3);
                    st << "    <triangle v1=\"" << std::to_string(myPoints[0]) << "\" v2=\"" <<
                    std::to_string(myPoints[1]) + "\" v3=\""
                    << std::to_string(myPoints[2]) << "\" pid=\""
                    << std::to_string(this->colorgroupId)
                    << "\" p1=\"" << std::to_string(i1) << "\" p2=\""
                    << std::to_string(i2) << "\" p3=\"" << std::to_string(i3) << "\"/>\n";
                    break;
                }
            // Using prim color. There will be one color per prim in the color group.
            case ColorTypes::PRIM:
                {
                    int i1 = getColorIndex(this->colorsByGroup[this->colorgroupId], primIndex, 0);
                    st << "    <triangle v1=\"" << std::to_string(myPoints[0]) << "\" v2=\""
                    << std::to_string(myPoints[1]) + "\" v3=\"" << std::to_string(myPoints[2])
                    << "\" pid=\"" << std::to_string(this->colorgroupId)
                    << "\" p1=\"" << std::to_string(i1) << "\"/>\n";
                    break;
                }
            // We treat detail color and no color the same way by assigning a default
            // object-level color to the model.
            case ColorTypes::DETAIL:
            case ColorTypes::NONE:
                {
                    st << "    <triangle v1=\"" << std::to_string(myPoints[0]) << "\" v2=\""
                    << std::to_string(myPoints[1]) + "\" v3=\"" << std::to_string(myPoints[2]) << "\"";
                    if (!noSurfaceProperty) {
                        st << " pid=\"" << std::to_string(this->defaultColorResource) << "\" p1=\"0\"";
                        this->defaultColorUsed = true;
                    }
                    st << "/>\n";
                    break;
                }
            }
        }
        this->modelOutput.append(st.str());        
    }

    this->modelOutput.append("  </triangles>\n");
    this->modelOutput.append(" </mesh>\n");
    this->modelOutput.append(" </object>\n");

    LOG_DEBUG(this->debug, "Exiting write3mfObjectMesh");
    return ErrorCode::SUCCESS;
}


//
// Add this item to the list of items to output. Since we're currently outputting
// everything as one object, there will be only one item in the list.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::write3mfItem(const GU_Detail* gdp, int objectId) {

    LOG_DEBUG(this->debug, "Entering write3mfItem");
    std::string uuid_str = generatePseudoUUID();
    this->modelOutput.append(" <item objectid=\"" + std::to_string(objectId));
    this->modelOutput.append("\" transform=\"" + SOP_Save3mf::TRANSFORM_TRIVIAL
        + "\" p:UUID=\"" + uuid_str + "\"/>\n");

    LOG_DEBUG(this->debug, "Exiting write3mfItem");
    return ErrorCode::SUCCESS;
}


//
// Put an error or warning from a save on the node, and remember it. Houdini clears a node's messages at the
// start of every cook, and the node usually cooks again soon after a save, so showLastSaveMessages() puts
// them back on each cook that doesn't save, until the next save. Each is also printed to the console, with the
// node's path, so it's there for a save run from hython or a script, where nobody sees the node.
//
std::string
SOP_Save3mf::messagePrefix() {
    UT_String path;
    this->getFullPath(path);
    return std::string("Save3mf ") + (path.isstring() ? path.buffer() : "") + ": ";
}

void
SOP_Save3mf::saveError(const std::string& message) {
    std::cerr << this->messagePrefix() << "Error: " << message << std::endl;
    this->addError(SOP_MESSAGE, message.c_str());
    this->lastSaveErrors.push_back(message);
}

void
SOP_Save3mf::saveWarning(const std::string& message) {
    // The same warning can come up for several objects; show it once.
    for (const std::string& existing : this->lastSaveWarnings) {
        if (existing == message) {
            return;
        }
    }
    std::cerr << this->messagePrefix() << "Warning: " << message << std::endl;
    this->addWarning(SOP_MESSAGE, message.c_str());
    this->lastSaveWarnings.push_back(message);
}

void
SOP_Save3mf::showLastSaveMessages() {
    for (const std::string& message : this->lastSaveErrors) {
        this->addWarning(SOP_MESSAGE, ("The last save failed: " + message).c_str());
    }
    for (const std::string& message : this->lastSaveWarnings) {
        this->addWarning(SOP_MESSAGE, message.c_str());
    }
}


//
// All the primitives of a detail, as a list of offsets.
//
static std::vector<GA_Offset>
allPrims(const GU_Detail* gdp) {
    std::vector<GA_Offset> prims;
    for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
        prims.push_back(*it);
    }
    return prims;
}


//
// Check that every primitive is a triangle, and put a clear error on the node if not. where says which
// geometry this is in messages: empty for the input, or e.g. " inside a packed primitive". A packed primitive
// has a single vertex and its triangles inside it, so it gets its own message.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::checkPrimitives(const GU_Detail* gdp, const std::string& where) {
    GA_Size numPacked = 0;
    GA_Size numVolumes = 0;
    GA_Size numOther = 0;
    GA_Index firstOther = -1;
    GA_Size firstOtherVerts = 0;
    for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
        const GA_Primitive *primPtr = gdp->getPrimitive(*it);
        if (GU_PrimPacked::isPackedPrimitive(primPtr->getTypeDef())) {
            ++numPacked;
        } else if (isVolumePrimitive(primPtr)) {
            ++numVolumes; // Volumes of the input itself were already taken out, so these are inside packed geometry
        } else if (primPtr->getVertexCount() != 3) {
            if (numOther == 0) {
                firstOther = gdp->primitiveIndex(*it);
                firstOtherVerts = primPtr->getVertexCount();
            }
            ++numOther;
        }
    }
    if (numPacked > 0) {
        std::string message = "The input contains " + std::to_string(numPacked)
            + " packed primitive(s). Unpack them first, or turn on Write Packed Primitives as Instances.";
        this->saveError(message);
        return ErrorCode::BAD_GEO;
    }
    if (numVolumes > 0) {
        std::string message = std::to_string(numVolumes) + " volume primitive(s)" + where + " can't be written: "
            "Save3mf doesn't yet write volumes inside packed primitives. Unpack them first.";
        this->saveError(message);
        return ErrorCode::BAD_GEO;
    }
    if (numOther > 0) {
        std::string message = "3mf requires mesh faces to be triangles, but " + std::to_string(numOther)
            + " primitive(s)" + where + " are not triangles. The first is primitive " + std::to_string(firstOther)
            + ", with " + std::to_string(firstOtherVerts) + " vertices. Triangulate first, e.g. with a Divide SOP.";
        this->saveError(message);
        return ErrorCode::BAD_GEO;
    }
    return ErrorCode::SUCCESS;
}


//
// The warning for a Mesh Name parameter that sets mesh_name attributes aside, as for Title and out_title.
//
void
SOP_Save3mf::warnMeshNameIgnored() {
    this->saveWarning("Mesh Name parameter is set, but a 'mesh_name' primitive attribute is also present on "
        "the input geometry; the parameter value was used instead of the attribute. "
        "Clear Mesh Name (its default is empty) to use the primitive attribute mesh_name instead.");
}


//
// The name of one object made of the primitives prims: the Mesh Name parameter if it's set (with a warning if
// that sets mesh_name attributes aside), otherwise the first non-empty mesh_name primitive attribute value, or
// no name if there's neither (Mesh Name is empty by default).
// One object can have only one name, so if the primitives carry several different names, the first is used,
// with a warning. where is as for checkPrimitives().
//
std::string
SOP_Save3mf::singleObjectName(const GU_Detail* gdp, const std::vector<GA_Offset>& prims, const std::string& where) {
    GA_ROHandleS name_h(gdp, GA_ATTRIB_PRIMITIVE, "mesh_name");
    std::string first;
    bool several = false;
    if (name_h.isValid()) {
        for (GA_Offset off : prims) {
            const UT_StringHolder &n = name_h.get(off);
            if (!n.isstring()) {
                continue;
            }
            if (first.empty()) {
                first = n.toStdString();
            } else if (first != n.toStdString()) {
                several = true;
                break;
            }
        }
    }

    if (!this->mesh.empty()) {
        if (!first.empty()) {
            this->warnMeshNameIgnored();
        }
        return this->mesh;
    }
    if (several) {
        this->saveWarning("The primitives" + where + " have several different mesh_name values, but they were "
            "saved as one object, which can have only one name; the first, '" + first + "', was used."
            + (where.empty() ? " Turn on Split into Objects to keep them as separate objects." : ""));
    }
    return first;
}


//
// For Split into Objects: divide the primitives prims into objects by the value of the Object Attribute, an
// integer or string primitive attribute. Objects come in the order their first primitive appears. Each is
// named as Title and the out_* attributes work: a non-empty Mesh Name parameter names every object (3mf object
// names needn't be unique), with a warning if that sets aside mesh_name attributes. With Mesh Name empty, each
// object takes the mesh_name attribute of its first primitive (Read3mf writes it), or no name. If the
// Object Attribute is missing, everything goes in one object, with a warning, and parts is left empty.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::gatherObjects(const GU_Detail* gdp, const std::vector<GA_Offset>& prims, std::vector<ObjectPart>& parts) {
    parts.clear();

    if (this->objectAttrib.empty()) {
        this->saveWarning("Split into Objects is on but Object Attribute is empty, so everything "
            "was saved as one object.");
        return ErrorCode::SUCCESS;
    }

    GA_ROHandleS str_h(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
    GA_ROHandleI int_h(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
    if (!str_h.isValid() && !int_h.isValid()) {
        std::string message = "Split into Objects is on, but there's no integer or string primitive attribute named '"
            + this->objectAttrib + "', so everything was saved as one object.";
        this->saveWarning(message);
        return ErrorCode::SUCCESS;
    }
    GA_ROHandleS name_h(gdp, GA_ATTRIB_PRIMITIVE, "mesh_name");

    const std::string &meshParm = this->mesh;  // The Mesh Name parameter
    bool meshNameIgnored = false;              // a mesh_name attribute set aside because Mesh Name is set

    std::map<std::string, size_t> partOfValue; // attribute value (as text) -> index into parts
    for (GA_Offset primOffset : prims) {
        std::string value;
        if (str_h.isValid()) {
            const UT_StringHolder &sv = str_h.get(primOffset);
            value = sv.isstring() ? sv.toStdString() : std::string();
        } else {
            value = std::to_string(int_h.get(primOffset));
        }

        auto found = partOfValue.find(value);
        if (found == partOfValue.end()) {
            ObjectPart part;
            std::string attrName;
            if (name_h.isValid()) {
                const UT_StringHolder &n = name_h.get(primOffset);
                if (n.isstring()) {
                    attrName = n.toStdString();
                }
            }
            if (!meshParm.empty()) {
                part.name = meshParm;
                if (!attrName.empty()) {
                    meshNameIgnored = true;
                }
            } else if (!attrName.empty()) {
                part.name = attrName;
            }
            partOfValue[value] = parts.size();
            parts.push_back(part);
            found = partOfValue.find(value);
        }
        parts[found->second].prims.push_back(primOffset);
    }

    // As for Title and out_title: say so when the parameter sets an attribute aside.
    if (meshNameIgnored) {
        this->warnMeshNameIgnored();
    }

    // With an integer attribute, keep its values as the objects' ids in the file, so a file read by Read3mf
    // (which sets object_id from them) is saved back with the same ids. checkObjectIds() has already made sure
    // they're all 1 or greater. 3mf ids must be unique among all resources, so buildModel() numbers the colors
    // and textures after the largest of them. With a string attribute the objects are numbered automatically.
    if (int_h.isValid() && !str_h.isValid()) {
        for (ObjectPart &part : parts) {
            part.fileId = int_h.get(part.prims.front());
        }
    }

    LOG_DEBUG(this->debug, "Split into " << parts.size() << " objects by attribute " << this->objectAttrib);
    return ErrorCode::SUCCESS;
}


//
// If the Object Attribute is an integer primitive attribute, check that its values on the primitives prims can
// be 3mf ids, which must be 1 or greater. If not, put an error on the node naming the first bad value. Applies
// with Split into Objects on or off, since the values become ids either way. where is as for checkPrimitives().
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::checkObjectIds(const GU_Detail* gdp, const std::vector<GA_Offset>& prims, const std::string& where) {
    if (this->objectAttrib.empty()) {
        return ErrorCode::SUCCESS;
    }
    GA_ROHandleS str_h(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
    GA_ROHandleI int_h(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
    if (str_h.isValid() || !int_h.isValid()) {
        return ErrorCode::SUCCESS; // A string attribute or none: objects are numbered automatically
    }
    for (GA_Offset off : prims) {
        int value = int_h.get(off);
        if (value <= 0) {
            std::string message = "The '" + this->objectAttrib + "' attribute is " + std::to_string(value)
                + " on primitive " + std::to_string(gdp->primitiveIndex(off)) + where + ", but 3mf object ids "
                "must be 1 or greater. Change the values (e.g. add 1), or delete the attribute to have the objects "
                "numbered automatically.";
            this->saveError(message);
            return ErrorCode::BAD_GEO;
        }
    }
    return ErrorCode::SUCCESS;
}


//
// The id of one object made of the primitives prims: the Object Attribute's value on the first of them, if
// it's an integer attribute, otherwise 0 (meaning: number it automatically). One object can have only one id,
// so if the primitives carry several different values, the first is used, with a warning.
//
int
SOP_Save3mf::singleObjectId(const GU_Detail* gdp, const std::vector<GA_Offset>& prims, const std::string& where) {
    if (this->objectAttrib.empty() || prims.empty()) {
        return 0;
    }
    GA_ROHandleS str_h(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
    GA_ROHandleI int_h(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
    if (str_h.isValid() || !int_h.isValid()) {
        return 0;
    }
    int first = int_h.get(prims.front());
    for (GA_Offset off : prims) {
        if (int_h.get(off) != first) {
            this->saveWarning("The primitives" + where + " have several different '" + this->objectAttrib
                + "' values, but they were saved as one object, which can have only one id; the first, "
                + std::to_string(first) + ", was used."
                + (where.empty() ? " Turn on Split into Objects to keep them as separate objects." : ""));
            break;
        }
    }
    return first;
}


//
// A 3mf transform attribute value from a Houdini matrix. Both use row vectors, so the 3mf matrix is the
// Houdini one without its last column: m00 m01 m02 m10 m11 m12 m20 m21 m22 m30 m31 m32.
//
static std::string
transformString(const UT_Matrix4D& m) {
    std::stringstream st;
    st << std::setprecision(10);
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 3; ++col) {
            if (row != 0 || col != 0) {
                st << " ";
            }
            double v = m(row, col);
            st << (std::abs(v) < 1e-12 ? 0.0 : v); // no "-0" or 1e-17 noise
        }
    }
    return st.str();
}


//
// Write a build item placing the object objId with the transform xform (3mf form, see transformString()).
//
void
SOP_Save3mf::writeItem(int objId, const std::string& xform) {
    std::string uuid_str = generatePseudoUUID();
    this->modelOutput.append(" <item objectid=\"" + std::to_string(objId) + "\" transform=\"" + xform
        + "\" p:UUID=\"" + uuid_str + "\"/>\n");
}


//
// Write Packed Primitives as Instances: take the input apart into
//  - work: one detail holding the input's own (unpacked) primitives first, then the primitives of each distinct
//    packed geometry, so the existing color, texture and mesh code can run over all of them at once;
//  - topPrims: the input's own primitives, as offsets in work, split into topParts if Split into Objects is on;
//  - geos: one entry per distinct packed geometry (instances share one), with its primitives in work and the
//    packed primitives inside it (packs inside packs, written as components);
//  - placements: the input's packed primitives, each a geometry and its full transform (one build item each).
// Ids and names are worked out from each geometry's own attributes before merging, since merging fills in
// default values (e.g. object_id 0) for geometries that don't have an attribute. Attributes on the packed
// primitives themselves are not used.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::gatherPacked(const GU_Detail* input, GU_Detail& work, std::vector<GA_Offset>& topPrims,
    std::vector<ObjectPart>& topParts, int& topId, std::string& topName,
    std::vector<PackedGeo>& geos, std::vector<PackedPlacement>& placements) {

    std::map<const GU_Detail*, size_t> geoIndex;    // distinct packed geometry -> index into geos
    ErrorCode err = ErrorCode::SUCCESS;

    // Colors set on the packed primitives (or their points) can't be written: in 3mf, colors belong to the mesh,
    // so every placement of one object looks the same.
    if (GA_ROHandleV3(input, GA_ATTRIB_PRIMITIVE, "Cd").isValid() || GA_ROHandleV3(input, GA_ATTRIB_POINT, "Cd").isValid()) {
        this->saveWarning("The input has a Cd attribute. Colors on the packed primitives themselves (or their "
            "points) aren't written: 3mf colors belong to each object's mesh, so all instances of an object look "
            "the same. Only colors inside the packed geometry are used.");
    }

    // Copy a detail without its packed primitives, recording each one's geometry and transform; check and
    // analyze what's left; then append it to work. Returns the new primitives' offsets in work.
    std::function<ErrorCode(const GU_Detail*, bool, int, std::vector<GA_Offset>&, std::vector<PackedPlacement>&,
        std::vector<ObjectPart>*, int*, std::string*)> addDetail;

    std::function<ErrorCode(const GU_Detail*, int, size_t&)> addGeo =
        [&](const GU_Detail* src, int depth, size_t& index) -> ErrorCode {
        auto found = geoIndex.find(src);
        if (found != geoIndex.end()) {
            index = found->second;
            return ErrorCode::SUCCESS;
        }
        index = geos.size();
        geoIndex[src] = index;
        geos.push_back(PackedGeo());
        std::vector<GA_Offset> prims;
        std::vector<PackedPlacement> children;
        int fileId = 0;
        std::string name;
        ErrorCode e = addDetail(src, false, depth, prims, children, nullptr, &fileId, &name);
        if (e != ErrorCode::SUCCESS) {
            return e;
        }
        // geos may have grown (and moved) during the recursion, so index it afresh.
        geos[index].prims = prims;
        geos[index].children = children;
        geos[index].fileId = fileId;
        geos[index].name = name;
        return ErrorCode::SUCCESS;
    };

    addDetail = [&](const GU_Detail* src, bool isInput, int depth, std::vector<GA_Offset>& primsOut,
        std::vector<PackedPlacement>& placementsOut, std::vector<ObjectPart>* partsOut, int* idOut,
        std::string* nameOut) -> ErrorCode {
        if (depth > 32) {
            this->saveError("Packed primitives are nested more than 32 levels deep; unpack some of them first.");
            return ErrorCode::BAD_GEO;
        }
        const std::string where = isInput ? std::string() : std::string(" inside a packed primitive");

        GU_Detail tmp;
        tmp.duplicate(*src);
        std::vector<GA_Offset> packedOffsets;
        for (GA_Iterator it(tmp.getPrimitiveRange()); !it.atEnd(); ++it) {
            const GA_Primitive *primPtr = tmp.getPrimitive(*it);
            if (!GU_PrimPacked::isPackedPrimitive(primPtr->getTypeDef())) {
                continue;
            }
            const GU_PrimPacked *packed = static_cast<const GU_PrimPacked *>(primPtr);
            GU_ConstDetailHandle handle = packed->getPackedDetail();
            if (!handle.isValid() || handle.gdp() == nullptr) {
                this->saveError("A packed primitive" + where + " is of a kind Save3mf can't read ("
                    + primPtr->getTypeDef().getToken().toStdString() + "). Unpack it first.");
                return ErrorCode::BAD_GEO;
            }
            this->packedHandles.push_back(handle); // keeps the geometry alive while we use its address
            size_t childIndex = 0;
            ErrorCode e = addGeo(handle.gdp(), depth + 1, childIndex);
            if (e != ErrorCode::SUCCESS) {
                return e;
            }
            PackedPlacement placement;
            placement.geo = childIndex;
            packed->getFullTransform4(placement.xform);
            placementsOut.push_back(placement);
            packedOffsets.push_back(*it);
        }
        for (GA_Offset off : packedOffsets) {
            tmp.destroyPrimitiveOffset(off, true);
        }

        // What's left must be triangles, with usable ids; work out the object(s) it makes.
        {
            ErrorCode e = this->checkPrimitives(&tmp, where);
            if (e != ErrorCode::SUCCESS) {
                return e;
            }
            std::vector<GA_Offset> tmpPrims = allPrims(&tmp);
            e = this->checkObjectIds(&tmp, tmpPrims, where);
            if (e != ErrorCode::SUCCESS) {
                return e;
            }
            std::vector<ObjectPart> tmpParts;
            if (partsOut != nullptr && this->splitObjects && !tmpPrims.empty()) {
                e = this->gatherObjects(&tmp, tmpPrims, tmpParts);
                if (e != ErrorCode::SUCCESS) {
                    return e;
                }
            }
            if (tmpParts.empty() && !tmpPrims.empty()) {
                if (idOut != nullptr) {
                    *idOut = this->singleObjectId(&tmp, tmpPrims, where);
                }
                if (nameOut != nullptr) {
                    *nameOut = this->singleObjectName(&tmp, tmpPrims, where);
                }
            }

            // Append to work. Merging appends the primitives in order, so primitive i of tmp becomes
            // primitive first + i of work.
            GA_Index first = work.getNumPrimitives();
            work.merge(tmp);
            for (GA_Offset off : tmpPrims) {
                primsOut.push_back(work.primitiveOffset(first + tmp.primitiveIndex(off)));
            }
            if (partsOut != nullptr) {
                for (ObjectPart &part : tmpParts) {
                    for (GA_Offset &off : part.prims) {
                        off = work.primitiveOffset(first + tmp.primitiveIndex(off));
                    }
                }
                *partsOut = tmpParts;
            }
        }
        return ErrorCode::SUCCESS;
    };

    err = addDetail(input, true, 0, topPrims, placements, &topParts, &topId, &topName);
    return err;
}


//
// Write the object(s) for packed geometry i, after the ones it refers to: a mesh object for its own
// primitives, and, if it contains packed primitives, a components object holding that mesh and one component
// per packed primitive. A mirrored placement (negative determinant) turns a mesh inside out, so it is written
// as a mesh object of its own with the transform applied and the winding corrected, placed with no transform.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::writePackedGeo(const GU_Detail* work, std::vector<PackedGeo>& geos, size_t i) {
    if (geos[i].written) {
        return ErrorCode::SUCCESS;
    }
    geos[i].written = true;

    for (const PackedPlacement &child : geos[i].children) {
        if (child.xform.determinant() >= 0) {
            ErrorCode e = this->writePackedGeo(work, geos, child.geo);
            if (e != ErrorCode::SUCCESS) {
                return e;
            }
        }
    }

    PackedGeo &geo = geos[i];
    bool hasChildren = !geo.children.empty();
    if (!geo.prims.empty()) {
        if (geo.fileId > 0 && !hasChildren) {
            geo.meshObjId = geo.fileId;
        } else {
            geo.meshObjId = this->resourceId++;
        }
        ErrorCode e = this->write3mfObjectMesh(work, geo.meshObjId, geo.name, &geo.prims);
        if (e != ErrorCode::SUCCESS) {
            return e;
        }
    }
    if (!hasChildren) {
        geo.objId = geo.meshObjId; // 0 for an empty geometry, which is then skipped
        return ErrorCode::SUCCESS;
    }

    // Components: mirrored children first get their own baked mesh objects.
    std::vector<std::pair<int, std::string>> components; // object id, transform
    if (geo.meshObjId > 0) {
        components.push_back({geo.meshObjId, SOP_Save3mf::TRANSFORM_TRIVIAL});
    }
    for (const PackedPlacement &child : geos[i].children) {
        if (child.xform.determinant() < 0) {
            int bakedId = 0;
            ErrorCode e = this->writeMirrored(work, geos, child, bakedId);
            if (e != ErrorCode::SUCCESS) {
                return e;
            }
            if (bakedId > 0) {
                components.push_back({bakedId, SOP_Save3mf::TRANSFORM_TRIVIAL});
            }
        } else if (geos[child.geo].objId > 0) {
            components.push_back({geos[child.geo].objId, transformString(child.xform)});
        }
    }

    PackedGeo &g = geos[i];
    g.objId = (g.fileId > 0) ? g.fileId : this->resourceId++;
    std::string uuid_str = generatePseudoUUID();
    this->modelOutput.append("<object id=\"" + std::to_string(g.objId) + "\"" + nameAttribute(g.name)
        + " type=\"model\" p:UUID=\"" + uuid_str + "\">\n");
    this->modelOutput.append(" <components>\n");
    for (const auto &component : components) {
        this->modelOutput.append("  <component objectid=\"" + std::to_string(component.first) + "\" transform=\""
            + component.second + "\" p:UUID=\"" + generatePseudoUUID() + "\"/>\n");
    }
    this->modelOutput.append(" </components>\n");
    this->modelOutput.append("</object>\n");
    return ErrorCode::SUCCESS;
}


//
// A mirrored placement of a packed geometry: write the geometry as a mesh object of its own, with the
// placement's transform applied to its points and the winding corrected. Only for a geometry without packed
// primitives inside it. bakedId is the new object's id, or 0 for an empty geometry.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::writeMirrored(const GU_Detail* work, std::vector<PackedGeo>& geos, const PackedPlacement& placement,
    int& bakedId) {
    bakedId = 0;
    const PackedGeo &geo = geos[placement.geo];
    if (!geo.children.empty()) {
        this->saveError("A packed primitive with a mirroring transform (negative scale) contains packed "
            "primitives itself, which Save3mf can't write. Unpack it first.");
        return ErrorCode::BAD_GEO;
    }
    if (geo.prims.empty()) {
        return ErrorCode::SUCCESS;
    }
    this->saveWarning("Some packed primitives have mirroring transforms (negative scale). Each was written as an "
        "object of its own with the mirroring applied, since a mirrored instance would turn its mesh inside out.");
    bakedId = this->resourceId++;
    return this->write3mfObjectMesh(work, bakedId, geo.name, &geo.prims, &placement.xform);
}


//
// Read the Volumes list into volumeEntries. Each entry has all the fields, whatever its role; only its role's are
// used.
//
void
SOP_Save3mf::gatherVolumeEntries(fpreal t) {
    this->volumeEntries.clear();
    const int n = static_cast<int>(this->evalInt("volumes", 0, t));
    for (int i = 1; i <= n; ++i) {
        int instance = i;
        UT_String pattern;
        this->evalStringInst("volumeName#", &instance, pattern, 0, t);
        const int role = static_cast<int>(this->evalIntInst("volumeRole#", &instance, 0, t));
        VolumeEntry entry;
        entry.pattern = pattern.toStdString();
        entry.role = (role == 1) ? VolumeRole::COLOR : (role == 2) ? VolumeRole::PROPERTY
                   : (role == 3) ? VolumeRole::MATERIAL : VolumeRole::LEVELSET;
        UT_String text;
        this->evalStringInst("propertyName#", &instance, text, 0, t);
        entry.propertyName = text.toStdString();
        text = "";
        this->evalStringInst("propertyNamespace#", &instance, text, 0, t);
        entry.propertyNamespace = text.toStdString();
        entry.propertyRequired = this->evalIntInst("propertyRequired#", &instance, 0, t) != 0;
        text = "";
        this->evalStringInst("materialName#", &instance, text, 0, t);
        entry.baseName = text.toStdString();
        for (int c = 0; c < 3; ++c) {
            entry.displayColor[c] = static_cast<float>(this->evalFloatInst("materialColor#", &instance, c, t));
        }
        this->volumeEntries.push_back(entry);
    }
}


//
// The id of the <v:volumedata> for the object objId, writing it (and the <basematerials> its composite uses) if
// no object with the same combination has one yet; 0 if no field part applies to the object. What applies, of the
// field parts whose image stacks have been written:
//   Color:      the color volume for objId, or else the one for every object (id 0).
//   Material:   the material volumes for objId, or if there are none, those for every object. Together they make
//               the object's <v:composite>, with a <basematerials> of their base materials in the same order.
//   Property:   the property volumes for objId, and those for every object whose property (namespace and name)
//               objId doesn't have its own.
// Marks the parts it uses as used. Must be called between objects, since it may write resources: before the
// <object> that refers to the volume data.
//
int
SOP_Save3mf::volumeDataFor(int objId) {
    std::vector<FieldPart> &parts = this->fieldParts;
    auto isFor = [&](const FieldPart& part, VolumeRole role, bool own) {
        return part.role == role && part.functionId > 0 && (own ? (part.fileId > 0 && part.fileId == objId)
                                                                 : part.fileId == 0);
    };

    std::vector<size_t> chosen; // composite materials first, then the color, then the properties (the schema's order)
    for (int pass = 0; pass < 2 && chosen.empty(); ++pass) {
        for (size_t i = 0; i < parts.size(); ++i) {
            if (isFor(parts[i], VolumeRole::MATERIAL, pass == 0)) {
                chosen.push_back(i);
            }
        }
    }
    const size_t numMaterials = chosen.size();
    int color = -1;
    for (int pass = 0; pass < 2 && color < 0; ++pass) {
        for (size_t i = 0; i < parts.size() && color < 0; ++i) {
            if (isFor(parts[i], VolumeRole::COLOR, pass == 0)) {
                color = static_cast<int>(i);
            }
        }
    }
    if (color >= 0) {
        chosen.push_back(static_cast<size_t>(color));
    }
    std::vector<size_t> own;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (isFor(parts[i], VolumeRole::PROPERTY, true)) {
            own.push_back(i);
        }
    }
    chosen.insert(chosen.end(), own.begin(), own.end());
    for (size_t i = 0; i < parts.size(); ++i) {
        if (!isFor(parts[i], VolumeRole::PROPERTY, false)) {
            continue;
        }
        bool shadowed = false;
        for (size_t o : own) {
            shadowed = shadowed || (parts[o].propertyName == parts[i].propertyName
                                    && parts[o].propertyNamespace == parts[i].propertyNamespace);
        }
        if (!shadowed) {
            chosen.push_back(i);
        }
    }
    if (chosen.empty()) {
        return 0;
    }
    for (size_t i : chosen) {
        parts[i].used = true;
    }
    auto found = this->volumeDataIds.find(chosen);
    if (found != this->volumeDataIds.end()) {
        return found->second;
    }

    // The base materials the composite mixes: one <base> per material volume, in the order of the mappings
    int baseMaterialsId = 0;
    if (numMaterials > 0) {
        baseMaterialsId = this->resourceId++;
        this->modelOutput.append("<basematerials id=\"" + std::to_string(baseMaterialsId) + "\">\n");
        for (size_t m = 0; m < numMaterials; ++m) {
            const FieldPart &part = parts[chosen[m]];
            const std::array<float, 3> display = {part.displayColor[0], part.displayColor[1], part.displayColor[2]};
            this->modelOutput.append(" <base name=\"" + xmlEscape(part.baseName) + "\" displaycolor=\"#"
                + convertColor(display, this->convertSRGB) + "\"/>\n");
        }
        this->modelOutput.append("</basematerials>\n");
    }

    const int id = this->resourceId++;
    this->volumeDataIds[chosen] = id;
    this->modelOutput.append("<v:volumedata id=\"" + std::to_string(id) + "\">\n");
    // Where the field is, for each element: its function and transform, and its voxel size as the feature size
    auto fieldAttributes = [&](const FieldPart& part, const char* channel) {
        return " functionid=\"" + std::to_string(part.functionId) + "\" channel=\"" + channel + "\" transform=\""
            + part.transform + "\" minfeaturesize=\"" + numberString(part.minFeatureSize) + "\"";
    };
    if (numMaterials > 0) {
        this->modelOutput.append(" <v:composite basematerialid=\"" + std::to_string(baseMaterialsId) + "\">\n");
        for (size_t m = 0; m < numMaterials; ++m) {
            this->modelOutput.append("  <v:materialmapping" + fieldAttributes(parts[chosen[m]], "red") + "/>\n");
        }
        this->modelOutput.append(" </v:composite>\n");
    }
    for (size_t c = numMaterials; c < chosen.size(); ++c) {
        const FieldPart &part = parts[chosen[c]];
        if (part.role == VolumeRole::COLOR) {
            this->modelOutput.append(" <v:color" + fieldAttributes(part, "color") + "/>\n");
        } else {
            this->modelOutput.append(" <v:property" + fieldAttributes(part, part.vector ? "color" : "red") + " name=\""
                + this->propertyPrefixes[part.propertyNamespace] + ":" + part.propertyName + "\" required=\""
                + (part.propertyRequired ? "true" : "false") + "\"/>\n");
        }
    }
    this->modelOutput.append("</v:volumedata>\n");
    LOG_DEBUG(this->debug, "Wrote volume data " << id << " for object " << objId << ": " << numMaterials
        << " material(s), " << (color >= 0 ? "a color, " : "no color, ") << (chosen.size() - numMaterials
        - (color >= 0 ? 1 : 0)) << " propert(ies)");
    return id;
}


//
// Find the volume primitives (VDBs and Houdini volumes) of the input. Every one goes in volumePrims, since none of
// them is written as part of a mesh. Each is matched against the Volumes list, entry by entry, the first match
// deciding:
//   Level Set: a scalar volume whose name matches becomes a LevelSetPart, written as a level set object.
//   Color:     a vector volume (a VDB) whose name matches, or three scalar volumes whose names are a matching
//              name plus .x, .y and .z (or .r, .g and .b), become a color FieldPart (in fieldParts).
//   Property:  a scalar volume whose name matches becomes a property FieldPart, named by the entry's Property Name
//              (or the volume's property_name attribute, or its name) in the entry's Namespace (or the volume's
//              property_namespace attribute). Read3mf sets those attributes. A vector volume (a VDB) whose name
//              matches, or three scalar volumes whose names are a matching name plus .x, .y and .z (or .r, .g and
//              .b), become a vector property FieldPart, as for Color.
//   Material:  a scalar volume whose name matches becomes a material FieldPart: one material's contribution to the
//              mix, with the entry's Base Name and Display Color, or with the volume's base_material and
//              base_displaycolor attributes (or its name and the Display Color) if Base Name is empty.
// Volumes that match no entry are left out, with a warning.
//
// Ids follow the same rules as mesh objects: the Object Attribute's value on the volume primitive (if it's an
// integer attribute). For a level set it's the object's id; for the others, the id of the object they apply to. 0
// means "number it automatically" for a level set (merging a volume with geometry that has object_id gives the
// volume 0), and "every object" for the others. A negative id is an error. A level set's name is the Mesh Name
// parameter, or else the volume primitive's mesh_name attribute.
//
// Also gives each property namespace a prefix to declare on <model> (propertyPrefixes): the one written before a
// colon in Property Name (or the property_name attribute), or else pr1, pr2 and so on.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::gatherVolumes(const GU_Detail* gdp, std::vector<LevelSetPart>& levelsets, std::vector<GA_Offset>& volumePrims) {
    levelsets.clear();
    volumePrims.clear();
    this->fieldParts.clear();
    this->volumeDataIds.clear();
    this->propertyPrefixes.clear();

    GA_ROHandleS name_h(gdp, GA_ATTRIB_PRIMITIVE, "name");
    GA_ROHandleS meshName_h(gdp, GA_ATTRIB_PRIMITIVE, "mesh_name");
    GA_ROHandleS propertyName_h(gdp, GA_ATTRIB_PRIMITIVE, "property_name");
    GA_ROHandleS propertyNamespace_h(gdp, GA_ATTRIB_PRIMITIVE, "property_namespace");
    GA_ROHandleS baseMaterial_h(gdp, GA_ATTRIB_PRIMITIVE, "base_material");
    GA_ROHandleV3 baseDisplayColor_h(gdp, GA_ATTRIB_PRIMITIVE, "base_displaycolor");
    GA_ROHandleS idStr_h;
    GA_ROHandleI idInt_h;
    if (!this->objectAttrib.empty()) {
        idStr_h.bind(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
        idInt_h.bind(gdp, GA_ATTRIB_PRIMITIVE, this->objectAttrib.c_str());
    }
    const bool intIds = idInt_h.isValid() && !idStr_h.isValid();
    auto stringOf = [](const GA_ROHandleS& h, GA_Offset off) -> std::string {
        if (!h.isValid()) {
            return std::string();
        }
        const UT_StringHolder &s = h.get(off);
        return s.isstring() ? trimmed(s.toStdString()) : std::string();
    };

    // The id on a volume primitive; false (with an error on the node) if it's negative
    auto idOf = [&](GA_Offset off, const std::string& what, int& id) -> bool {
        id = intIds ? static_cast<int>(idInt_h.get(off)) : 0;
        if (id < 0) {
            this->saveError("The '" + this->objectAttrib + "' attribute is " + std::to_string(id) + " on " + what
                + " (primitive " + std::to_string(gdp->primitiveIndex(off)) + "), but 3mf object ids must be 1 or "
                "greater. Set it to 1 or more, or to 0.");
            return false;
        }
        return true;
    };

    // A property part's name, prefix, namespace and Required, from the entry, or else from the attributes of the
    // volume primitive attrPrim (property_name, property_namespace, which Read3mf sets), or else the part's volume
    // name. False, with an error on the node, if they can't be written.
    auto setPropertyFields = [&](FieldPart& part, const VolumeEntry& entry, GA_Offset attrPrim,
                                 const std::string& what) -> bool {
        part.propertyName = trimmed(entry.propertyName);
        if (part.propertyName.empty()) {
            part.propertyName = stringOf(propertyName_h, attrPrim);
        }
        if (part.propertyName.empty()) {
            part.propertyName = part.volumeName;
        }
        part.propertyNamespace = trimmed(entry.propertyNamespace);
        if (part.propertyNamespace.empty()) {
            part.propertyNamespace = stringOf(propertyNamespace_h, attrPrim);
        }
        part.propertyRequired = entry.propertyRequired;
        // An optional prefix before a colon, e.g. p3d:conductivity
        const size_t colon = part.propertyName.find(':');
        if (colon != std::string::npos) {
            part.propertyPrefix = part.propertyName.substr(0, colon);
            part.propertyName = part.propertyName.substr(colon + 1);
            std::string lower = part.propertyPrefix;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (!isXmlName(part.propertyPrefix) || part.propertyPrefix.find('.') != std::string::npos) {
                this->saveError("The prefix '" + part.propertyPrefix + "' (for " + what + ") can't be "
                    "used: a prefix is made of letters, digits, _ and -, and doesn't start with a digit "
                    "or -. Change Property Name, or leave out the prefix and its colon to have one "
                    "chosen for you.");
                return false;
            }
            if (part.propertyPrefix == "m" || part.propertyPrefix == "p" || part.propertyPrefix == "v"
                || part.propertyPrefix == "i" || lower.compare(0, 3, "xml") == 0) {
                this->saveError("The prefix '" + part.propertyPrefix + "' (for " + what + ") is already "
                    "used in 3mf files for something else (m, p, v and i stand for the Materials, "
                    "Production, Volumetric and Implicit extensions, and names starting with xml are "
                    "reserved). Choose another, e.g. your initials or your company's.");
                return false;
            }
        }
        if (!isXmlName(part.propertyName)) {
            this->saveError("The property name '" + part.propertyName + "' (for " + what + ") can't be "
                "used: a property name is made of letters, digits, _, - and ., and doesn't start with a "
                "digit, -, or . (an XML name), with an optional prefix before a colon (p3d:conductivity). "
                "Set Property Name, or rename the volume.");
            return false;
        }
        if (part.propertyNamespace.empty()) {
            this->saveError("The property '" + part.propertyName + "' (" + what + ") has no namespace. "
                "3mf property names must belong to a namespace (a URI, e.g. "
                "http://www.example.com/3mf/properties/2026/12) that says what they mean: set its "
                "entry's Namespace, or give the volume a property_namespace attribute.");
            return false;
        }
        return true;
    };

    // Colors made of three scalar volumes, collected by name and id: the volumes for x, y and z
    std::map<std::pair<std::string, int>, std::array<GA_Offset, 3>> triplets;
    std::vector<std::pair<std::string, int>> tripletOrder;

    // Vector properties made of three scalar volumes, collected by entry, name and id: the volumes for x, y and z,
    // and whether each one's whole name also matches the entry (so it can be written as a scalar property of its
    // own if the three aren't all there)
    struct PropertyTriplet {
        size_t                      entry = 0;
        std::string                 name;
        int                         id = 0;
        std::array<GA_Offset, 3>    offs = {GA_INVALID_OFFSET, GA_INVALID_OFFSET, GA_INVALID_OFFSET};
        std::array<bool, 3>         wholeNameMatches = {false, false, false};
    };
    std::vector<PropertyTriplet> propertyTriplets;

    std::vector<std::string> ignored;   // names of the volumes left out, each once
    bool meshNameIgnored = false;       // a mesh_name attribute set aside because Mesh Name is set
    for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
        const GA_Primitive* prim = gdp->getPrimitive(*it);
        if (!isVolumePrimitive(prim)) {
            continue;
        }
        volumePrims.push_back(*it);

        const std::string volumeName = stringOf(name_h, *it);
        const std::string shownName = volumeName.empty() ? std::string("(unnamed)") : volumeName;
        const GEO_PrimVDB* vdb = dynamic_cast<const GEO_PrimVDB*>(prim);
        const int tupleSize = vdb ? vdb->getTupleSize() : 1;
        // A scalar volume that's one component of a vector: its name without the .x/.y/.z (or .r/.g/.b)
        std::string baseName;
        int component = -1;
        if (volumeName.size() > 2 && volumeName[volumeName.size() - 2] == '.') {
            const char c = volumeName.back();
            component = (c == 'x' || c == 'r') ? 0 : (c == 'y' || c == 'g') ? 1 : (c == 'z' || c == 'b') ? 2 : -1;
            if (component >= 0) {
                baseName = volumeName.substr(0, volumeName.size() - 2);
            }
        }

        bool matched = false;
        for (size_t entryIndex = 0; entryIndex < this->volumeEntries.size(); ++entryIndex) {
            const VolumeEntry &entry = this->volumeEntries[entryIndex];
            if (entry.role == VolumeRole::LEVELSET) {
                if (!namePatternMatch(entry.pattern, volumeName)) {
                    continue;
                }
                LevelSetPart part;
                part.prim = *it;
                part.volumeName = volumeName;
                if (!idOf(*it, "the level set volume '" + volumeName + "'", part.fileId)) {
                    return ErrorCode::BAD_GEO;
                }
                const std::string attrName = stringOf(meshName_h, *it);
                if (!this->mesh.empty()) {
                    part.name = this->mesh;
                    meshNameIgnored = meshNameIgnored || !attrName.empty();
                } else {
                    part.name = attrName;
                }
                levelsets.push_back(part);
                matched = true;
                break;
            }

            if (entry.role == VolumeRole::PROPERTY) {
                // One component of a vector property made of three scalar volumes (name.x, .y, .z), matched by
                // the name they share, as for Color; or a whole property: a scalar volume, or a vector VDB
                const bool wholeNameMatches = namePatternMatch(entry.pattern, volumeName);
                const bool componentMatches = tupleSize == 1 && component >= 0
                                              && namePatternMatch(entry.pattern, baseName);
                if (!wholeNameMatches && !componentMatches) {
                    continue;
                }
                if (componentMatches) {
                    int id = 0;
                    if (!idOf(*it, "the property volume '" + volumeName + "'", id)) {
                        return ErrorCode::BAD_GEO;
                    }
                    auto found = std::find_if(propertyTriplets.begin(), propertyTriplets.end(),
                        [&](const PropertyTriplet& p) {
                            return p.entry == entryIndex && p.name == baseName && p.id == id;
                        });
                    if (found == propertyTriplets.end()) {
                        PropertyTriplet triplet;
                        triplet.entry = entryIndex;
                        triplet.name = baseName;
                        triplet.id = id;
                        propertyTriplets.push_back(triplet);
                        found = propertyTriplets.end() - 1;
                    }
                    if (found->offs[component] != GA_INVALID_OFFSET) {
                        this->saveError("There are two property volumes named like '" + volumeName + "' for object id "
                            + std::to_string(id) + ". (.x and .r, .y and .g, and .z and .b are the same component.)");
                        return ErrorCode::BAD_GEO;
                    }
                    found->offs[component] = *it;
                    found->wholeNameMatches[component] = wholeNameMatches;
                    matched = true;
                    break;
                }
                const std::string what = "the property volume '" + shownName + "'";
                if (tupleSize != 1 && tupleSize != 3) {
                    this->saveError("The volume '" + shownName + "' matches a Property entry, but holds "
                        + std::to_string(tupleSize) + " values per voxel; a property needs a scalar volume (one "
                        "value per voxel) or a vector volume (three).");
                    return ErrorCode::BAD_GEO;
                }
                FieldPart part;
                part.role = VolumeRole::PROPERTY;
                part.vector = (tupleSize == 3);
                part.prims.push_back(*it);
                part.volumeName = volumeName;
                if (!idOf(*it, what, part.fileId) || !setPropertyFields(part, entry, *it, what)) {
                    return ErrorCode::BAD_GEO;
                }
                this->fieldParts.push_back(part);
                matched = true;
                break;
            }

            if (entry.role == VolumeRole::MATERIAL) {
                if (!namePatternMatch(entry.pattern, volumeName)) {
                    continue;
                }
                const std::string what = "the material volume '" + shownName + "'";
                if (tupleSize != 1) {
                    this->saveError("The volume '" + shownName + "' matches a Material entry, but holds vectors; a "
                        "material's share of the mix needs a scalar volume, one value per voxel.");
                    return ErrorCode::BAD_GEO;
                }
                FieldPart part;
                part.role = VolumeRole::MATERIAL;
                part.prims.push_back(*it);
                part.volumeName = volumeName;
                if (!idOf(*it, what, part.fileId)) {
                    return ErrorCode::BAD_GEO;
                }
                part.baseName = trimmed(entry.baseName);
                part.displayColor = entry.displayColor;
                if (part.baseName.empty()) {
                    part.baseName = stringOf(baseMaterial_h, *it);
                    if (part.baseName.empty()) {
                        part.baseName = volumeName.empty() ? std::string("material") : volumeName;
                    } else if (baseDisplayColor_h.isValid()) {
                        part.displayColor = baseDisplayColor_h.get(*it);
                    }
                }
                this->fieldParts.push_back(part);
                matched = true;
                break;
            }

            // Color
            if (tupleSize == 3 && namePatternMatch(entry.pattern, volumeName)) {
                FieldPart part;
                part.role = VolumeRole::COLOR;
                part.prims.push_back(*it);
                part.volumeName = volumeName;
                if (!idOf(*it, "the color volume '" + volumeName + "'", part.fileId)) {
                    return ErrorCode::BAD_GEO;
                }
                this->fieldParts.push_back(part);
                matched = true;
                break;
            }
            if (tupleSize == 1 && component >= 0 && namePatternMatch(entry.pattern, baseName)) {
                int id = 0;
                if (!idOf(*it, "the color volume '" + volumeName + "'", id)) {
                    return ErrorCode::BAD_GEO;
                }
                const auto key = std::make_pair(baseName, id);
                auto found = triplets.find(key);
                if (found == triplets.end()) {
                    found = triplets.emplace(key, std::array<GA_Offset, 3>{GA_INVALID_OFFSET, GA_INVALID_OFFSET,
                                                                           GA_INVALID_OFFSET}).first;
                    tripletOrder.push_back(key);
                }
                if (found->second[component] != GA_INVALID_OFFSET) {
                    this->saveError("There are two color volumes named '" + volumeName + "' for object id "
                        + std::to_string(id) + ".");
                    return ErrorCode::BAD_GEO;
                }
                found->second[component] = *it;
                matched = true;
                break;
            }
            if (namePatternMatch(entry.pattern, volumeName)) {
                this->saveError("The volume '" + volumeName + "' matches a Color entry, but a color needs a vector "
                    "volume, or three volumes named like '" + volumeName + ".x', '" + volumeName + ".y' and '"
                    + volumeName + ".z'.");
                return ErrorCode::BAD_GEO;
            }
        }
        if (!matched) {
            if (std::find(ignored.begin(), ignored.end(), shownName) == ignored.end()) {
                ignored.push_back(shownName);
            }
        }
    }

    for (const auto &key : tripletOrder) {
        const std::array<GA_Offset, 3> &offs = triplets[key];
        static const char* const axisNames[3] = {".x", ".y", ".z"};
        for (int c = 0; c < 3; ++c) {
            if (offs[c] == GA_INVALID_OFFSET) {
                this->saveError("The color '" + key.first + "' (object id " + std::to_string(key.second) + ") is "
                    "missing its " + axisNames[c] + " volume: a color made of separate volumes needs all three.");
                return ErrorCode::BAD_GEO;
            }
        }
        FieldPart part;
        part.role = VolumeRole::COLOR;
        part.prims.assign(offs.begin(), offs.end());
        part.volumeName = key.first;
        part.fileId = key.second;
        this->fieldParts.push_back(part);
    }

    // Vector properties made of three scalar volumes. The name, namespace and Required come from the entry, or else
    // from the .x volume's attributes (Read3mf gives all three the same). If one or two are missing, but those there
    // match the entry by their whole names, they're scalar properties of their own (e.g. a property named
    // "depth.x", in a list entry *); otherwise it's an error.
    for (const PropertyTriplet &triplet : propertyTriplets) {
        static const char* const axisNames[3] = {".x", ".y", ".z"};
        const VolumeEntry &entry = this->volumeEntries[triplet.entry];
        std::string missing;
        bool allWhole = true;
        for (int c = 0; c < 3; ++c) {
            if (triplet.offs[c] == GA_INVALID_OFFSET) {
                missing += (missing.empty() ? "" : ", ") + std::string(axisNames[c]);
            } else {
                allWhole = allWhole && triplet.wholeNameMatches[c];
            }
        }
        if (missing.empty()) {
            FieldPart part;
            part.role = VolumeRole::PROPERTY;
            part.vector = true;
            part.prims.assign(triplet.offs.begin(), triplet.offs.end());
            part.volumeName = triplet.name;
            part.fileId = triplet.id;
            if (!setPropertyFields(part, entry, triplet.offs[0], "the vector property volumes '" + triplet.name
                                   + ".x', '.y' and '.z'")) {
                return ErrorCode::BAD_GEO;
            }
            this->fieldParts.push_back(part);
            continue;
        }
        if (!allWhole) {
            this->saveError("The vector property '" + triplet.name + "' (object id " + std::to_string(triplet.id)
                + ") is missing its " + missing + " volume(s): a vector property made of separate volumes needs all "
                "three, named like '" + triplet.name + ".x', '" + triplet.name + ".y' and '" + triplet.name
                + ".z'. For a scalar property, list the volume by its whole name.");
            return ErrorCode::BAD_GEO;
        }
        for (int c = 0; c < 3; ++c) {
            if (triplet.offs[c] == GA_INVALID_OFFSET) {
                continue;
            }
            FieldPart part;
            part.role = VolumeRole::PROPERTY;
            part.prims.push_back(triplet.offs[c]);
            part.volumeName = stringOf(name_h, triplet.offs[c]);
            part.fileId = triplet.id;
            if (!setPropertyFields(part, entry, triplet.offs[c], "the property volume '" + part.volumeName + "'")) {
                return ErrorCode::BAD_GEO;
            }
            this->fieldParts.push_back(part);
        }
    }

    // For each object id: one color (3mf volume data holds a single color), each base material once, and each
    // property (namespace and name) once
    {
        auto forWhat = [](int id) {
            return (id == 0) ? std::string("every object (object id 0)") : "object " + std::to_string(id);
        };
        std::map<std::pair<int, std::string>, std::string> seen; // (id, role and key) -> volume name
        for (const FieldPart &part : this->fieldParts) {
            std::string key;
            std::string problem;
            if (part.role == VolumeRole::COLOR) {
                key = "color";
                problem = "both color " + forWhat(part.fileId) + ", but an object can have only one volumetric "
                    "color.";
            } else if (part.role == VolumeRole::MATERIAL) {
                key = "material:" + part.baseName;
                problem = "are both the material '" + part.baseName + "' for " + forWhat(part.fileId) + ". Each "
                    "material can appear once in an object's mix; combine the volumes, or give them different Base "
                    "Names.";
            } else {
                key = "property:" + part.propertyNamespace + " " + part.propertyName;
                problem = "are both the property '" + part.propertyName + "' (namespace " + part.propertyNamespace
                    + ") for " + forWhat(part.fileId) + ", but an object can have each property only once.";
            }
            const auto id = std::make_pair(part.fileId, key);
            auto found = seen.find(id);
            if (found != seen.end()) {
                this->saveError("The volumes '" + found->second + "' and '" + part.volumeName + "' " + problem);
                return ErrorCode::BAD_GEO;
            }
            seen[id] = part.volumeName;
        }
    }

    // A prefix for each property namespace, declared on <model>: the one given in Property Name (p3d:conductivity)
    // first, and for namespaces without one, pr1, pr2 and so on. One prefix can't stand for two namespaces; a namespace
    // given two prefixes keeps the first, with a warning.
    std::map<std::string, std::string> prefixOwners; // prefix -> namespace
    for (const FieldPart &part : this->fieldParts) {
        if (part.role != VolumeRole::PROPERTY || part.propertyPrefix.empty()) {
            continue;
        }
        auto owner = prefixOwners.find(part.propertyPrefix);
        if (owner != prefixOwners.end() && owner->second != part.propertyNamespace) {
            this->saveError("The prefix '" + part.propertyPrefix + "' is given to two namespaces, "
                + owner->second + " and " + part.propertyNamespace + ", but a prefix can stand for only one. Give "
                "the properties of one of them another prefix.");
            return ErrorCode::BAD_GEO;
        }
        auto existing = this->propertyPrefixes.find(part.propertyNamespace);
        if (existing == this->propertyPrefixes.end()) {
            this->propertyPrefixes[part.propertyNamespace] = part.propertyPrefix;
            prefixOwners[part.propertyPrefix] = part.propertyNamespace;
        } else if (existing->second != part.propertyPrefix) {
            this->saveWarning("The namespace " + part.propertyNamespace + " is given the prefixes '" + existing->second
                + "' and '" + part.propertyPrefix + "'. A file declares one prefix per namespace, so all its "
                "properties are written with '" + existing->second + "'. (The prefix is only an abbreviation: the "
                "namespace is what says which property it is.)");
        }
    }
    int nextPrefix = 1;
    for (const FieldPart &part : this->fieldParts) {
        if (part.role != VolumeRole::PROPERTY || this->propertyPrefixes.count(part.propertyNamespace) != 0) {
            continue;
        }
        std::string prefix;
        do {
            prefix = "pr" + std::to_string(nextPrefix++);
        } while (prefixOwners.count(prefix) != 0);
        this->propertyPrefixes[part.propertyNamespace] = prefix;
        prefixOwners[prefix] = part.propertyNamespace;
    }

    if (meshNameIgnored) {
        this->warnMeshNameIgnored();
    }
    if (!ignored.empty()) {
        std::string list;
        for (const std::string &name : ignored) {
            list += (list.empty() ? "" : ", ") + name;
        }
        this->saveWarning("The input has volumes that don't match any entry of the Volumes list, so they weren't "
            "written: " + list + ".");
    }
    LOG_DEBUG(this->debug, "Found " << volumePrims.size() << " volume(s): " << levelsets.size() << " level set(s), "
        << this->fieldParts.size() << " color, property and material volume(s)");
    return ErrorCode::SUCCESS;
}


//
// Write an <v:image3d> holding the image sheets sheets (paths inside the package, without the leading slash).
//
void
SOP_Save3mf::writeImageStack(int imageId, const std::string& name, const int count[3],
                             const std::vector<std::string>& sheets) {
    this->modelOutput.append("<v:image3d id=\"" + std::to_string(imageId) + "\""
        + (name.empty() ? std::string() : " name=\"" + xmlEscape(name) + "\"") + ">\n");
    this->modelOutput.append(" <v:imagestack rowcount=\"" + std::to_string(count[1]) + "\" columncount=\""
        + std::to_string(count[0]) + "\" sheetcount=\"" + std::to_string(count[2]) + "\">\n");
    for (const std::string &sheet : sheets) {
        this->modelOutput.append("  <v:imagesheet path=\"/" + sheet + "\"/>\n");
    }
    this->modelOutput.append(" </v:imagestack>\n");
    this->modelOutput.append("</v:image3d>\n");
}


//
// Write the volume primitive of part as a level set object (3mf Volumetric Extension): an image stack of its
// voxels, a function that reads it, a box mesh bounding it, and the object itself. objId is the object's id. If a
// color, material or property volume applies to this object (volumeDataFor()), the level set refers to its volume
// data.
//
// The voxels are those findVoxelGrid() picks. Each sheet of the stack is one PNG, one voxel thick, sheet 0 at the
// bottom (lowest index in the volume's third axis). In each sheet, columns follow the volume's first axis and rows
// its second, with row 0 at the top, as in all 3mf images (Volumetric Extension, Figure 3-1).
//
// The PNG samples run from 0 to 1, mapped onto [vmin, vmax]: the volume's lowest and highest values, or with
// Distance Range set, -range to +range (values outside it are clamped). The function's valueoffset and valuescale
// turn them back into distances. The level set's transform maps the object's coordinates onto the stack's UVW
// coordinates, which places it where the volume is with no transform on its build item.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::writeLevelSet(const GU_Detail* gdp, const LevelSetPart& part, int& objId) {
    objId = 0;
    const std::string what = "The level set volume '" + (part.volumeName.empty() ? std::string("(unnamed)")
        : part.volumeName) + "'";
    const GA_Primitive* prim = gdp->getPrimitive(part.prim);
    const GEO_PrimVDB* vdb = dynamic_cast<const GEO_PrimVDB*>(prim);
    if (vdb && vdb->getTupleSize() != 1) {
        this->saveError(what + " holds vectors, but a level set needs one distance per voxel. Choose a scalar "
            "signed distance volume (e.g. from VDB from Polygons).");
        return ErrorCode::BAD_GEO;
    }
    if (vdb && !vdb->isSDF()) {
        this->saveWarning(what + " isn't marked as a signed distance field (its VDB class isn't level set). It was "
            "written as one anyway: negative values inside, zero on the surface, positive outside.");
    }
    VoxelGrid grid;
    const std::string problem = findVoxelGrid(prim, grid);
    if (!problem.empty()) {
        this->saveError(what + problem);
        return ErrorCode::BAD_GEO;
    }
    const int* lo = grid.lo;
    const int* count = grid.count;
    auto valueAt = [&](int i, int j, int k) -> double { return voxelValue(prim, i, j, k); };

    UT_AutoInterrupt progress(("Writing level set " + part.volumeName).c_str());

    // The range of values to store
    double vmin = 0.0;
    double vmax = 0.0;
    if (this->distanceRange > 0.0) {
        vmin = -this->distanceRange;
        vmax = this->distanceRange;
        if (this->distanceRange < 2.0 * grid.voxelSize) {
            this->saveWarning("Distance Range (" + numberString(this->distanceRange) + ") is less than two voxel "
                "sizes of " + what + " (voxel size " + numberString(grid.voxelSize) + "), so its surface may come "
                "out lumpy. 3 to 5 voxel sizes is safe.");
        }
    } else {
        vmin = 1e300;
        vmax = -1e300;
        for (int k = 0; k < count[2]; ++k) {
            if (progress.wasInterrupted()) {
                this->saveError("The save was interrupted.");
                return ErrorCode::BAD_GEO;
            }
            for (int j = 0; j < count[1]; ++j) {
                for (int i = 0; i < count[0]; ++i) {
                    const double v = valueAt(lo[0] + i, lo[1] + j, lo[2] + k);
                    if (v == v) { // not NaN
                        vmin = std::min(vmin, v);
                        vmax = std::max(vmax, v);
                    }
                }
            }
        }
    }
    if (!(vmax > vmin)) {
        this->saveError(what + " has the same value everywhere, so it has no surface to write.");
        return ErrorCode::BAD_GEO;
    }

    // Resource ids, in the order they're written below (each defined before it's used)
    const int imageId = this->resourceId++;
    const int functionId = this->resourceId++;
    const int boxId = this->resourceId++;
    objId = (part.fileId > 0) ? part.fileId : this->resourceId++;

    // The image stack: one PNG per sheet, in /3D/volumetric/<name>_<image id>/ as the spec recommends
    const std::string folder = "3D/volumetric/" + safeFolderName(part.volumeName) + "_" + std::to_string(imageId) + "/";
    if (!createIntermediateDirectories(this->tmpDir + folder + "sheet.png")) {
        this->saveError("Couldn't make the folder " + this->tmpDir + folder + " for the images of " + what + ".");
        return ErrorCode::FILE_FAILURE;
    }
    const int digits = std::max(4, static_cast<int>(std::to_string(count[2] - 1).size()));
    const double maxSample = (this->volumeBitDepth == 16) ? 65535.0 : 255.0;
    bool anyInside = false;
    bool anyOutside = false;
    std::vector<std::string> sheets;
    std::vector<uint16_t> samples(static_cast<size_t>(count[0]) * count[1]);
    for (int k = 0; k < count[2]; ++k) {
        if (progress.wasInterrupted()) {
            this->saveError("The save was interrupted.");
            return ErrorCode::BAD_GEO;
        }
        for (int row = 0; row < count[1]; ++row) {
            const int j = count[1] - 1 - row; // row 0 is the top of the image: the highest v
            for (int i = 0; i < count[0]; ++i) {
                double v = valueAt(lo[0] + i, lo[1] + j, lo[2] + k);
                if (!(v == v)) {
                    v = vmax; // NaN: outside
                }
                anyInside = anyInside || v < 0.0;
                anyOutside = anyOutside || v > 0.0;
                const double t = (std::min(vmax, std::max(vmin, v)) - vmin) / (vmax - vmin);
                samples[static_cast<size_t>(row) * count[0] + i] = static_cast<uint16_t>(std::floor(t * maxSample + 0.5));
            }
        }
        std::stringstream sheetName;
        sheetName << folder << "sheet" << std::setfill('0') << std::setw(digits) << k << ".png";
        if (!writePNG(this->tmpDir + sheetName.str(), count[0], count[1], 1, this->volumeBitDepth, samples)) {
            this->saveError("Couldn't write the image " + this->tmpDir + sheetName.str() + " for " + what + ".");
            return ErrorCode::FILE_FAILURE;
        }
        sheets.push_back(sheetName.str());
        this->volumeSheets.push_back(sheetName.str());
    }
    if (!anyInside) {
        this->saveWarning(what + " has no negative values, so nothing is inside its surface: the level set object "
            "is empty. Level sets are negative inside, as VDB from Polygons makes them.");
    } else if (!anyOutside) {
        this->saveWarning(what + " has no positive values, so everything is inside its surface: the level set "
            "object fills its whole box.");
    }

    const UT_Matrix4D toObject = stackToObject(grid);
    UT_Matrix4D objectToStack = toObject;
    objectToStack.invert();

    // <v:image3d> and the function that samples it
    this->writeImageStack(imageId, part.volumeName, count, sheets);
    this->modelOutput.append("<v:functionfromimage3d id=\"" + std::to_string(functionId) + "\""
        + (part.volumeName.empty() ? std::string() : " displayname=\"" + xmlEscape(part.volumeName) + "\"")
        + " image3did=\"" + std::to_string(imageId) + "\" filter=\"linear\" valueoffset=\"" + numberString(vmin)
        + "\" valuescale=\"" + numberString(vmax - vmin)
        + "\" tilestyleu=\"clamp\" tilestylev=\"clamp\" tilestylew=\"clamp\"/>\n");

    // The box the level set is evaluated in: the stack's outer bounds, as a closed mesh, wound counterclockwise
    // seen from outside (3mf Core). It isn't placed by a build item, so it isn't printed itself.
    static const int boxTriangles[12][3] = {
        {0, 2, 3}, {0, 3, 1},   // w = 0
        {4, 5, 7}, {4, 7, 6},   // w = 1
        {0, 1, 5}, {0, 5, 4},   // v = 0
        {2, 6, 7}, {2, 7, 3},   // v = 1
        {0, 4, 6}, {0, 6, 2},   // u = 0
        {1, 3, 7}, {1, 7, 5},   // u = 1
    };
    const bool mirrored = grid.axes.determinant() < 0.0; // a mirroring transform turns the box inside out
    this->modelOutput.append("<object id=\"" + std::to_string(boxId) + "\" type=\"model\" p:UUID=\""
        + generatePseudoUUID() + "\">\n");
    this->modelOutput.append(" <mesh>\n  <vertices>\n");
    for (int corner = 0; corner < 8; ++corner) {
        const UT_Vector3D uvw((corner & 1) ? 1.0 : 0.0, (corner & 2) ? 1.0 : 0.0, (corner & 4) ? 1.0 : 0.0);
        const UT_Vector3D p = uvw * toObject;
        this->modelOutput.append("    <vertex x=\"" + numberString(p[0]) + "\" y=\"" + numberString(p[1]) + "\" z=\""
            + numberString(p[2]) + "\"/>\n");
    }
    this->modelOutput.append("  </vertices>\n  <triangles>\n");
    for (const auto &tri : boxTriangles) {
        const int a = tri[0];
        const int b = mirrored ? tri[2] : tri[1];
        const int c = mirrored ? tri[1] : tri[2];
        this->modelOutput.append("    <triangle v1=\"" + std::to_string(a) + "\" v2=\"" + std::to_string(b)
            + "\" v3=\"" + std::to_string(c) + "\"/>\n");
    }
    this->modelOutput.append("  </triangles>\n </mesh>\n</object>\n");

    // The level set object. Undefined values count as the highest stored value: outside.
    const int volumeDataId = this->volumeDataFor(objId);
    this->modelOutput.append("<object id=\"" + std::to_string(objId) + "\"" + nameAttribute(part.name)
        + " type=\"model\" p:UUID=\"" + generatePseudoUUID() + "\">\n");
    this->modelOutput.append(" <v:levelset functionid=\"" + std::to_string(functionId) + "\" channel=\"red\""
        + " transform=\"" + transformString(objectToStack) + "\" minfeaturesize=\"" + numberString(grid.voxelSize)
        + "\" meshid=\"" + std::to_string(boxId) + "\" meshbboxonly=\"true\" fallbackvalue=\"" + numberString(vmax)
        + "\"" + (volumeDataId > 0 ? " volumeid=\"" + std::to_string(volumeDataId) + "\"" : std::string())
        + "/>\n");
    this->modelOutput.append("</object>\n");

    LOG_DEBUG(this->debug, "Wrote level set object " << objId << " from volume '" << part.volumeName << "': "
        << count[0] << " x " << count[1] << " x " << count[2] << " voxels, values " << vmin << " to " << vmax);
    return ErrorCode::SUCCESS;
}


//
// Write the volume(s) of a field part as an image stack and a function that reads it (3mf Volumetric Extension),
// and record in the part what refers to them: functionId, the transform from object coordinates to the stack, and
// the voxel size as the feature size. The <v:volumedata> that uses them is written for each object, just before it
// (volumeDataFor()).
//
// The voxels and the layout of the stack are as for level sets (writeLevelSet()); a color made of three volumes
// needs them to have the same voxels. The transform is right for objects whose coordinates are the input's own:
// meshes not inside packed primitives, and level sets. The values:
//   Color:     RGB, as they are, clamped to 0 to 1. The 3mf Volumetric Extension takes volumetric color as linear
//              sRGB, which is what Houdini's Cd is, so Convert sRGB doesn't apply.
//   Material:  gray, as they are, clamped to 0 to 1, the range of a mixing contribution.
//   Property:  gray, from the volume's lowest value to its highest, which the function's valueoffset and valuescale
//              turn back into the volume's own values (as for level sets), so any range of values can be stored.
//              A vector property is RGB, the three components sharing one range (lowest to highest of all three),
//              since a function has one valueoffset and one valuescale for all its channels.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::writeFieldVolume(const GU_Detail* gdp, FieldPart& part) {
    const char* kind = (part.role == VolumeRole::COLOR) ? "color" : (part.role == VolumeRole::MATERIAL) ? "material"
                     : part.vector ? "vector property" : "property";
    const std::string what = std::string("The ") + kind + " volume '" + (part.volumeName.empty()
        ? std::string("(unnamed)") : part.volumeName) + "'";
    std::vector<const GA_Primitive*> prims;
    for (GA_Offset off : part.prims) {
        prims.push_back(gdp->getPrimitive(off));
    }
    const bool isColor = (part.role == VolumeRole::COLOR);
    // Three values per voxel for a color or a vector property: from one vector VDB, or from three scalar volumes
    const int channels = (isColor || part.vector) ? 3 : 1;
    const GEO_PrimVDB* vectorVdb = (channels == 3 && prims.size() == 1) ? dynamic_cast<const GEO_PrimVDB*>(prims[0])
                                                                        : nullptr;

    VoxelGrid grid;
    std::string problem = findVoxelGrid(prims[0], grid);
    if (!problem.empty()) {
        this->saveError(what + problem);
        return ErrorCode::BAD_GEO;
    }
    for (size_t c = 1; c < prims.size(); ++c) {
        VoxelGrid other;
        problem = findVoxelGrid(prims[c], other);
        if (!problem.empty()) {
            this->saveError(what + problem);
            return ErrorCode::BAD_GEO;
        }
        if (!sameVoxelGrid(grid, other)) {
            this->saveError(what + " is made of three volumes whose voxels don't line up. Make them on the same "
                "grid, or resample them to match (e.g. with a Volume Resample SOP).");
            return ErrorCode::BAD_GEO;
        }
    }
    const int* lo = grid.lo;
    const int* count = grid.count;
    // The value(s) of voxel (i, j, k): a color's or vector property's three channels, or one value in [0]
    auto valuesAt = [&](int i, int j, int k) -> UT_Vector3D {
        if (vectorVdb) {
            return UT_Vector3D(vectorVdb->getValueAtIndexV3(i, j, k));
        }
        if (channels == 3) {
            return UT_Vector3D(voxelValue(prims[0], i, j, k), voxelValue(prims[1], i, j, k),
                               voxelValue(prims[2], i, j, k));
        }
        return UT_Vector3D(voxelValue(prims[0], i, j, k), 0.0, 0.0);
    };

    UT_AutoInterrupt progress((std::string("Writing ") + kind + " " + part.volumeName).c_str());

    // The range of values the samples run over: 0 to 1, or for a property, the volume's own (for a vector property,
    // one range covering all three components: a function has one valueoffset and valuescale for every channel)
    double vmin = 0.0;
    double vmax = 1.0;
    if (part.role == VolumeRole::PROPERTY) {
        vmin = 1e300;
        vmax = -1e300;
        for (int k = 0; k < count[2]; ++k) {
            if (progress.wasInterrupted()) {
                this->saveError("The save was interrupted.");
                return ErrorCode::BAD_GEO;
            }
            for (int j = 0; j < count[1]; ++j) {
                for (int i = 0; i < count[0]; ++i) {
                    const UT_Vector3D values = valuesAt(lo[0] + i, lo[1] + j, lo[2] + k);
                    for (int c = 0; c < channels; ++c) {
                        const double v = values[c];
                        if (v == v) { // not NaN
                            vmin = std::min(vmin, v);
                            vmax = std::max(vmax, v);
                        }
                    }
                }
            }
        }
        if (vmin > vmax) {
            vmin = vmax = 0.0; // only NaN
        }
    }
    // A property with one value everywhere stores 0 in every sample, and the value as the offset
    const double span = (vmax > vmin) ? (vmax - vmin) : 1.0;

    const int imageId = this->resourceId++;
    part.functionId = this->resourceId++;

    const std::string folder = "3D/volumetric/" + safeFolderName(part.volumeName) + "_" + std::to_string(imageId) + "/";
    if (!createIntermediateDirectories(this->tmpDir + folder + "sheet.png")) {
        this->saveError("Couldn't make the folder " + this->tmpDir + folder + " for the images of " + what + ".");
        return ErrorCode::FILE_FAILURE;
    }
    const int digits = std::max(4, static_cast<int>(std::to_string(count[2] - 1).size()));
    const double maxSample = (this->volumeBitDepth == 16) ? 65535.0 : 255.0;
    // Values within half a step of 0 or 1 (float rounding, as from primuv() blending point colors) store the same
    // as 0 or 1, so only values further out are reported as clamped.
    const double tolerance = 0.5 / maxSample;
    bool clamped = false;
    double lowest = 0.0;
    double highest = 1.0;
    std::vector<std::string> sheets;
    std::vector<uint16_t> samples(static_cast<size_t>(count[0]) * count[1] * channels);
    for (int k = 0; k < count[2]; ++k) {
        if (progress.wasInterrupted()) {
            this->saveError("The save was interrupted.");
            return ErrorCode::BAD_GEO;
        }
        for (int row = 0; row < count[1]; ++row) {
            const int j = count[1] - 1 - row; // row 0 is the top of the image: the highest v
            for (int i = 0; i < count[0]; ++i) {
                const UT_Vector3D values = valuesAt(lo[0] + i, lo[1] + j, lo[2] + k);
                for (int c = 0; c < channels; ++c) {
                    double v = values[c];
                    if (!(v == v)) {
                        v = vmin; // NaN
                    }
                    if (part.role != VolumeRole::PROPERTY && (v < -tolerance || v > 1.0 + tolerance)) {
                        clamped = true;
                        lowest = std::min(lowest, v);
                        highest = std::max(highest, v);
                    }
                    const double t = (std::min(vmax, std::max(vmin, v)) - vmin) / span;
                    samples[(static_cast<size_t>(row) * count[0] + i) * channels + c]
                        = static_cast<uint16_t>(std::floor(t * maxSample + 0.5));
                }
            }
        }
        std::stringstream sheetName;
        sheetName << folder << "sheet" << std::setfill('0') << std::setw(digits) << k << ".png";
        if (!writePNG(this->tmpDir + sheetName.str(), count[0], count[1], channels, this->volumeBitDepth, samples)) {
            this->saveError("Couldn't write the image " + this->tmpDir + sheetName.str() + " for " + what + ".");
            return ErrorCode::FILE_FAILURE;
        }
        sheets.push_back(sheetName.str());
        this->volumeSheets.push_back(sheetName.str());
    }
    if (clamped) {
        this->saveWarning(what + " has values from " + numberString(lowest) + " to " + numberString(highest)
            + ", which were clamped to 0 to 1: " + (isColor ? "3mf volumetric colors run from 0 to 1."
                : "a material's share of the mix runs from 0 (none) to 1."));
    }

    UT_Matrix4D objectToStack = stackToObject(grid);
    objectToStack.invert();
    part.transform = transformString(objectToStack);
    part.minFeatureSize = grid.voxelSize;
    this->writeImageStack(imageId, part.volumeName, count, sheets);
    this->modelOutput.append("<v:functionfromimage3d id=\"" + std::to_string(part.functionId) + "\""
        + (part.volumeName.empty() ? std::string() : " displayname=\"" + xmlEscape(part.volumeName) + "\"")
        + " image3did=\"" + std::to_string(imageId) + "\" filter=\"linear\" valueoffset=\"" + numberString(vmin)
        + "\" valuescale=\"" + numberString(vmax > vmin ? vmax - vmin : 1.0) + "\""
        + " tilestyleu=\"clamp\" tilestylev=\"clamp\" tilestylew=\"clamp\"/>\n");

    LOG_DEBUG(this->debug, "Wrote " << kind << " volume '" << part.volumeName << "' as function " << part.functionId
        << ": " << count[0] << " x " << count[1] << " x " << count[2] << " voxels, values " << vmin << " to " << vmax);
    return ErrorCode::SUCCESS;
}


//
// Whether a shader is one Read3mf made to preview the layers attributes: Read3mf marks the material network it puts
// its shaders in with the user data palace3d_preview (as hou.Node.setUserData() would).
//
static bool
isReadPreview(const OP_Node* shaderNode) {
    for (const OP_Node* node = shaderNode; node != nullptr; node = node->getParent()) {
        UT_StringHolder value;
        if (node->getUserData(UT_StringHolder("palace3d_preview"), value)) {
            return true;
        }
    }
    return false;
}


//
// Add a texture file to the package: an <m:texture2d> (in textureOutput), under a name of its own in /3D/Texture/
// (files with the same name from different folders get a number added), and the file itself, which doOutput()
// copies in. textureId is its resource id. The caller checks first that the file isn't already in (primTextDict).
// Used for shaders' textures (saveTextures()) and texture layers (saveLayers()).
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::addTexture(const std::string& path, int& textureId) {
    // Convert texture file path to std::filesystem::path for cross-platform handling
    std::filesystem::path fsPath(path);
    std::string tFileStr = fsPath.filename().string();
    // Sanitize filename - replace characters that are problematic in URLs and filenames
    // This deals with the ? I was getting from opdef filenames that had ? in them as a separator
    std::replace(tFileStr.begin(), tFileStr.end(), '?', '_');
    std::replace(tFileStr.begin(), tFileStr.end(), ':', '_');
    std::replace(tFileStr.begin(), tFileStr.end(), '*', '_');
    std::replace(tFileStr.begin(), tFileStr.end(), '"', '_');
    
    std::string suffix = fsPath.extension().string();
    std::string testname = fsPath.stem().string();
    const std::string &textureFileKey = path;

    LOG_DEBUG(this->debug, "    We got texture info file: " << tFileStr);

    // Test if base name has been seen before, find a unique name if so
    if (this->primTextBaseDict.find(testname) != this->primTextBaseDict.end()) {
        int num = 1;
        std::string candidateName = testname;
        while (this->primTextBaseDict.find(candidateName) != this->primTextBaseDict.end()) {
            candidateName = testname + std::to_string(num);
            num++;
        }
        tFileStr = candidateName + suffix;
        this->primTextBaseDict[candidateName] = 1;
    } else {
        this->primTextBaseDict[testname] = 1;
    }

    this->primTextRewriteDict[textureFileKey] = tFileStr;
    this->primTextDict[textureFileKey] = textureId = this->resourceId;
    ++this->resourceId;

    // Add texture to output
    std::string stringy = std::string("<m:texture2d id=\"") + std::to_string(textureId)
        + std::string("\" path=\"/3D/Texture/") + tFileStr + std::string("\" contenttype=\"image/");
    std::string lower_s = return_lower(suffix);
    if (lower_s == std::string(".jpg") || lower_s == std::string(".jpeg")) {
        stringy = stringy + std::string("jpeg\" tilestyleu=\"wrap\" tilestylev=\"wrap\" />\n");
    } else if (lower_s == std::string(".png")) {
        stringy = stringy + std::string("png\" tilestyleu=\"wrap\" tilestylev=\"wrap\" />\n");
    } else {
        std::cerr << "Unaccepted texture file type suffix: " << suffix << std::endl;
        return ErrorCode::BAD_GEO;
    }
    this->textureOutput.append(stringy);
    return ErrorCode::SUCCESS;
}


//
// Go through the part and find the material assignments for all the primitives/vertices.
// Currently, even if the textures are repeated, I list a tex2coord for each vertex of each primitive.
// This should be optimized.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::saveTextures(const GU_Detail* gdp) {

    LOG_DEBUG(this->debug, "In saveTextures");

    // Go through prims and enter distinct textures in a key-value database.
    // Record which prims have which texture.
    // For each of those prims, find the vertices and their uv coordinates and which texture they have.
    // Then for the first texture, write to a string the vertices using it, repeat for other textures.
    // This way, when we get to writing the triangles, we know which texture group a triangle uses and
    // the tex2coord for each vertex.

    // Does the part have any material path?
    GA_ROHandleS shaderpath_h(gdp, GA_ATTRIB_PRIMITIVE, "shop_materialpath");
    if (!shaderpath_h.isValid()) {
        LOG_DEBUG(this->debug, "No texture on model.");
        return ErrorCode::SUCCESS;
    }
    GA_ROHandleS override_h(gdp, GA_ATTRIB_PRIMITIVE, "material_override");
    if (this->usedShaderOverride && !override_h.isValid()) {
        LOG_DEBUG(this->debug, "No override attribute for a textured object imported from read3mf()");
        return ErrorCode::BAD_GEO;
    }
    LOG_DEBUG(this->debug, "We have file-based or base color texture on this part, at least somewhere.");

    // Triangles with layers (the layers attribute, saveLayers()) take their surface from those alone, so their
    // shaders are skipped here: no texture2dgroup or colorgroup entries that nothing would use
    GA_ROHandleS layers_h(gdp, GA_ATTRIB_PRIMITIVE, "layers");
    GA_Size overShader = 0;
    GA_Index firstOverShader = -1;

    // Find the material path for each prim
    int thisTextureId = -1; // -1 cannot be a resourceId, so we can initialize with it
    UT_String shaderpath;
    for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
        GA_Offset offset = *it;
        int primNum = it.getIndex();
        
        LOG_DEBUG(this->debug, "PRIM " << primNum << ":");
        shaderpath = shaderpath_h.get(offset);
        std::string shaderstring(shaderpath.buffer());
        LOG_DEBUG(this->debug, "shader string is " << shaderpath.buffer());
        // Note that we seem to get a shader path even if there is no texture on this primitive!
        // We have to check if the shader node is valid
        OP_Node*   shaderNode = nullptr;
        shaderNode = OPgetDirector()->findNode(shaderstring.c_str());  // find via absolute path
        if (shaderNode == nullptr) {
            // No texture or base color texture on this primitive
            // this->primTexts[it.getIndex()] = TextureTypes::NONE;
            this->primTexts.push_back(-1);
            LOG_DEBUG(this->debug, "    No texture on this primitive.");
            continue;
        }
        // Only a shader with a base color (a Principled Shader, as Read3mf makes for colors and textures) says
        // anything Save3mf can write. Others, such as the layer-mixing nodes Read3mf makes for multiproperties,
        // don't: the triangle's color is in Cd, as Read3mf blends it there.
        if (!shaderNode->hasParm("basecolor_useTexture") || !shaderNode->hasParm("basecolor")) {
            this->primTexts.push_back(-1);
            LOG_DEBUG(this->debug, "    The shader " << shaderstring << " has no base color, so its color is Cd's.");
            continue;
        }

        if (layers_h.isValid()) {
            const UT_StringHolder& layers = layers_h.get(offset);
            if (layers.isstring() && layers.toStdString().find_first_not_of(" \t\n\r") != std::string::npos) {
                // A shader Read3mf made only shows the layers, so it's no reason to warn; one of your own is
                if (!isReadPreview(shaderNode)) {
                    if (overShader == 0) {
                        firstOverShader = primNum;
                    }
                    ++overShader;
                }
                this->primTexts.push_back(-1);
                continue;
            }
        }

        // Check which type of texture -- returns 0 or 1 (false or true)
        int useTexture = shaderNode->evalInt("basecolor_useTexture", /* component index */ 0, this->t);
        if (useTexture == 0) {
            // This means we're using the base color as a texture.
            //this->primTexts.push_back(thisTextureId);
            this->primTexts.push_back(-1);
            LOG_DEBUG(this->debug, "   Base color texture on this primitive.");
            std::array<float, 3> baseColor;
            shaderNode->evalFloats("basecolor", baseColor.data(), this->t);
            // Set up primColorDict with the color of this non-file texture
            {
                std::stringstream st;
                st << "    Red: " << baseColor[0] << ", Green: " << baseColor[1] << ", Blue: " << baseColor[2];
                //LOG_DEBUG(this->debug, st.str());
                this->primColorDict[it.getIndex()].color = baseColor;
                this->primColorDict[it.getIndex()].index =
                    this->primColorDict.size() - 1;
            }
            continue;
        }
        // This primitive uses file-based texture. Get the texture path
        UT_String textureFileParam;
        shaderNode->evalString(textureFileParam, "basecolor_texture", /* component index */ 0, this->t);
        LOG_DEBUG(this->debug, "textureFilePath will be " << textureFileParam.buffer());
        UT_StringHolder textureFilePath = textureFileParam.buffer();

        // Check for emptiness
        if (textureFilePath.empty() && !this->usedShaderOverride) {
            std::cerr << "Error: No texture file for this textured primitive." << std::endl;
            return ErrorCode::BAD_GEO;
        } else if (textureFilePath.empty()) { // We look for the texture path in the material_override attribute
            LOG_DEBUG(this->debug, "empty textureFilePath, so checking for override");
            // Assuming 'prim' is a GA_Primitive pointer
            //GA_ROHandleS override_h(gdp->findPrimitiveAttribute("material_override"));
            // 1. Outside the loop (only do this once for performance!)
            // Use the String Handle since Dictionaries are stored as JSON strings

            /*
            const GA_Attribute *found_attr = gdp->findPrimitiveAttribute("override_h");
            if (found_attr) {
                // getStorageClass() returns an enum like GA_STORECLASS_STRING, GA_STORECLASS_DICT, etc.
                LOG_DEBUG(this->debug, "Attribute exists! Storage Class: " << (int)found_attr->getStorageClass());
                LOG_DEBUG(this->debug, "Type Name: " << found_attr->getType().getTypeName());
            } else {
                LOG_DEBUG(this->debug, "Attribute 'override_h' NOT found on Primitives.");
            }
            */

            GA_ROHandleS override_h(gdp, GA_ATTRIB_PRIMITIVE, "override_h"); // MOVE ME OUTSIDE the loop XXXXX
            LOG_DEBUG(this->debug, "Back from getting override_h");

            if (override_h.isValid()) {
                LOG_DEBUG(this->debug, "override_h dict is valid");
                const char *json_cstr = override_h.get(offset);

                if (json_cstr && *json_cstr) {
                    LOG_DEBUG(this->debug, "json_cstr okay");
                    UT_Options options;
                    
                    // 1. Create the stream from the raw C-string
                    UT_IStream is(json_cstr, strlen(json_cstr), UT_ISTREAM_BINARY);
                    
                    // 2. Use the 2-argument load() candidate your compiler explicitly listed:
                    // bool load(const char *filename, UT_IStream &is);
                    // We provide a dummy filename as the first argument.
                    options.load("internal_json", is); 

                    // 3. Extract your data
                    int64 use_tex = options.getOptionI("basecolor_useTexture");
                    
                    UT_String tex_path;
                    options.getOptionS("basecolor_texture", tex_path);
                    LOG_DEBUG(this->debug, "We got past getOptions");

                    // 4. Using .length() as the absolute fallback for UT_String check
                    if (use_tex > 0 && tex_path.length() > 0) {
                        LOG_DEBUG(this->debug, "Yay. use_tex is " << use_tex << " and texture is " << tex_path);
                        textureFilePath = tex_path;
                    } else {
                        LOG_DEBUG(this->debug, "yuck, use_tex is " << use_tex);
                    }
                } else {
                    LOG_DEBUG(this->debug, "no good json_cstr");
                }
            } else {
                LOG_DEBUG(this->debug, "override_h dict is not valid");
            }
/*
            if (override_h.isValid()) {
                LOG_DEBUG(this->debug, "override_h is valid");
                // Get the JSON string from the attribute
                // Use the offset directly to get the string
                UT_StringHolder json_str = override_h.get(offset);
                const char* start = json_str.buffer();
                exint len = json_str.length();
                if (len >= 2 && start[0] == '"') {
                    LOG_DEBUG(this->debug, "We're adjusting the start buffer");
                    start++;
                    len -= 2;
                } else {
                    LOG_DEBUG(this->debug, "len was " << len);
                }
                
                //UT_IStream is((const char *)json_str, json_str.length(), UT_ISTREAM_ASCII);
                UT_IStream is(start, len, UT_ISTREAM_ASCII);
                UT_Options options;
                UT_JSONParser parser;

                if (options.load(parser, false, &is, true)) { // the false means don't ignore ignore errorz
                    LOG_DEBUG(this->debug, "Load worked. Option count: " << options.entries());
                    UT_String texturePath;
                    options.getOptionS("basecolor_texture", texturePath);
                    if (texturePath.isstring()) {
                        textureFilePath = UT_StringHolder(texturePath);
                        LOG_DEBUG(this->debug, "Found it: " << textureFilePath);
                    } else {
                        LOG_DEBUG(this->debug, "Key 'basecolor_texture'not found in options");
                    }

                    // In 20.5, getOptionS returns void, so we check existence separately
                    if (options.hasOption("basecolor_texture")) {
                        LOG_DEBUG(this->debug, "There was a basecolor_texture option");
                        UT_String texturePath;
                        options.getOptionS("basecolor_texture", texturePath);
                        
                        textureFilePath = UT_StringHolder(texturePath);
                        LOG_DEBUG(this->debug, "textureFilePath is now " << textureFilePath);
                    } else {
                        LOG_DEBUG(this->debug, "No basecolor_texture key in JSON");
                    }
                } else {
                    std::cerr << "Unable to parse JSON options" << std::endl;
                    return ErrorCode::BAD_GEO;
                }

                LOG_DEBUG(this->debug, "we got here");
                
                // Map search must use std::string conversion
                // std::string searchKey = textureFilePath.toStdString(); (Safe)
                // Or use .buffer() if textureFilePath is already populated
                if (!textureFilePath.isEmpty()) {
                    std::string key = textureFilePath.toStdString();
                    if (this->primTextDict.find(key) != this->primTextDict.end()) {
                        LOG_DEBUG(this->debug, "Got textureFilePath " << textureFilePath.buffer());
                    } else { LOG_DEBUG(this->debug, "key not found");} // XXXXXX
                } else {
                    std::cerr << "textureFilePath was isEmpty" << std::endl;
                        return ErrorCode::BAD_GEO;
                }
            } else {
                std::cerr << "There is no valid override attribute handler" << std::endl;
                return ErrorCode::BAD_GEO;
            }
*/
        }
        this->hasFileTexture = true; // We have file-based texture someplace on the model
        //LOG_DEBUG(this->debug, std::string("    File texture ") + textureFilePath);
        // Check if texture already added to primTextDict. If not, add it.
        // Keys are texture paths, values are the resourceId for the texture
        std::string textureFileKey = textureFilePath.toStdString();
        if (this->primTextDict.find(textureFileKey) != this->primTextDict.end()) {
            int thisTextureId = this->primTextDict[textureFileKey];
            LOG_DEBUG(this->debug, "    We already have this texture, with resourceId " << thisTextureId);
            this->primTexts.push_back(thisTextureId);
        } else { // New texture with a new path
            ErrorCode added = this->addTexture(textureFileKey, thisTextureId);
            if (added != ErrorCode::SUCCESS) {
                return added;
            }
            this->primTexts.push_back(thisTextureId);

        }
    }

    if (overShader > 0) {
        this->saveWarning(std::to_string(overShader) + " triangle(s) have both the 'layers' attribute and a shader "
            "(shop_materialpath) with a texture or base color, starting with primitive "
            + std::to_string(firstOverShader) + ". Their layers were written; the shader was ignored.");
    }

    if (!this->hasFileTexture) {
        // No file-based textures, so nothing more to do.
        LOG_DEBUG(this->debug, "Exiting saveTextures");
        return ErrorCode::SUCCESS;
    }

    GA_ROHandleV2 UV_h(gdp, GA_ATTRIB_VERTEX, "uv");
    if (!UV_h.isValid()) {
        std::cerr << "Error: Unable to retreive uv info on a model that uses file-based texture." << std::endl;
        return ErrorCode::BAD_GEO;
    }
    
    // Write out the texture groups.
    // For each entry in our texture dictionary, create a texture2dgroup. For each such group, cycle
    // through all the primitives to see which ones use this texture. If a primitive uses this
    // texture, cycle through its vertices to gather the uv's for this primitive's vertices' use of
    // the texture and create an entry in the text2coord list for each vertex. We begin with
    // vertIndex = 0 and increment it for each vertex so we can do a lookup later.
    for (const auto& pair : this->primTextDict) {
        int textureId = pair.second;
        int vertIndex = 0; // An index into the 3mf list of vertices/points
        std::string stringy = std::string("<m:texture2dgroup id=\"") + std::to_string(this->resourceId)
            + std::string("\" texid=\"") + std::to_string(textureId) + std::string("\">\n");
        this->textureOutput.append(stringy);
        int textGroupId = this->resourceId;
        ++this->resourceId;
        //LOG_DEBUG(this->debug, std::string("Set texture group id to ") + std::to_string(textGroupId));
        //LOG_DEBUG(this->debug, "About to cycle through prims in saveTextures:");
        for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
            GA_Offset offset = *it;
            int primNum = static_cast<int>(it.getIndex());
            // I'm still unsure about what I'll see with offsets and indices, so I have this
            // check here to see if I'm wrong.
            
	    /*
            if (static_cast<int>(offset) != primNum) {
                std::cerr << "Prim number " << std::to_string(primNum)
                    << " does not equal offset " << std::to_string(static_cast<int>(offset)) << std::endl;
                return ErrorCode::BAD_GEO;
            }
	    */

            if (this->primTexts[primNum] == textureId) { // This prim uses this texture
                //LOG_DEBUG(this->debug, std::string("Prim ") + std::to_string(primNum) + std::string(" uses texture ")
                    //+ std::to_string(textureId) + std::string(" and we have vertIndex ")
                    //+ std::to_string(vertIndex));
                this->primTextGroup[primNum] = textGroupId;
                // XXX Test if size matches current prim num for sanity check.
                // do vertices
                const GA_OffsetListRef vertices = gdp->getPrimitiveVertexList(it.getOffset());
                UT_Vector2 uv;
                for (GA_Offset vOffset : vertices) {
                    uv = UV_h.get(vOffset);
                    this->textureOutput.append(texCoordText(uv));
                }
                // record indices into texture groups for the prim's vertices
                if (this->flip) {
                    std::array<int, 3> newCoords = {vertIndex + 2, vertIndex + 1, vertIndex};
                    this->primTextCoords[primNum] = newCoords;
                } else {
                    std::array<int, 3> newCoords = {vertIndex, vertIndex + 1, vertIndex + 2};
                    this->primTextCoords[primNum] = newCoords;
                }
                
                vertIndex += 3;          
            }

        }
        this->textureOutput.append(std::string("</m:texture2dgroup>\n"));
    }
    
    //LOG_DEBUG(this->debug, "Before leaving saveTextures: \n");
    //printPrimTextCoords(this->primTextCoords, this->debug);

    LOG_DEBUG(this->debug, "Exiting saveTextures");
    return ErrorCode::SUCCESS;
}

//
// Check if a color is in the list of colors for this colorgroup already. If not, add it. Record which primitive and vertex
// should point to the color index in the list of colors for the colorgorup.
//
int
SOP_Save3mf::getOrAddColor(ColorGroup& group, const std::string& color, int primIndex, int localVert, bool& isNew) {
    auto it = group.colorIndex.find(color);
    if(it != group.colorIndex.end()) {
        isNew = false;
        int idx = it->second;
        group.colorIndices[primIndex][localVert] = idx;
        return idx;
    }
    isNew = true;
    int idx = group.colorIndex.size();
    group.colorIndex[color] = idx;
    group.colorIndices[primIndex][localVert] = idx;
    return idx;
}

//
// Return the index in the list of colors for the colorgroup for this primitive and vertex. If there isn't one set,
// return -1.
//
int
SOP_Save3mf::getColorIndex(ColorGroup& group, int primIndex, int localVert) {
    auto it = group.colorIndices.find(primIndex);
    if (it != group.colorIndices.end()) {
        return it->second[localVert];
    }
    return -1; // not found
}


//
// Go through the Houdini data and find all the color attributes -- whether
// on points, vertices, primitives or detail (the whole part). Create a 3mf default color group
// and assign a color to it, so it can be used for the object-level default property.
// Currently I only use a colorgroup for that default property, not a texture, even if the
// rest of the part is texture-only. Also, if the model has detail color, I use that color
// instead of the default (currently white) color for the object-level default property.
// The flow in this routine determines which of Houdini's color types will be written to
// the 3mf file -- vertex, point, primitive, or detail, if a triangle has more than one kind
// of such color attributes. The order of priority is vertex, point, prim, detail. Also, I
// write out a color for each point/vertex/etc., even if the colors are repeated. This should
// clearly be optimized.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::saveColors(const GU_Detail* gdp) {

    LOG_DEBUG(this->debug, "In saveColors");
    //LOG_DEBUG(this->debug, "Starting saveColors we have output " + this->modelOutput);

    if (this->primColorDict.size() > 0) { // We have triangles that will use a base color texture
        LOG_DEBUG(this->debug, "Geometry has a texture using base color texture.");
        //this->modelOutput.append(std::format("<m:colorgroup id=\"{}\">\n", resourceId));
        {
            std::stringstream st;
            st << "<m:colorgroup id=\"" << this->resourceId << "\">\n";
            this->baseColorGroupOutput.append(st.str());
        }
        this->primColorTextureGroupId = this->resourceId;
        ++this->resourceId;
        
        // Iterate over prims. If the prim is in the primColorDict (it has base color texture),
        // add that color to the list of colors in the color group.
        const GEO_Primitive *primPtr;
        GA_FOR_ALL_PRIMITIVES(gdp, primPtr) {
            GA_Index pIndex = it.getIndex();
            
            //LOG_DEBUG(this->debug, "primColorDict in use: We got prim id " + std::to_string(pIndex));

            // If prim is in primColorDict then we use the base color texture found there
            if (auto it = this->primColorDict.find(pIndex); it != this->primColorDict.end()) {
                const std::array<float, 3> CdFloat = it->second.color;
                std::string converted = convertColor(CdFloat, this->convertSRGB);
                {
                    std::stringstream st;
                    st << "  <m:color color=\"#";
                    st << converted;
                    st << "\"/>\n";
                    this->baseColorGroupOutput.append(st.str());
                }
            }            
        }
        this->baseColorGroupOutput.append("</m:colorgroup>\n");
    }

    // Now go on to do normal color recording -- when we write out the mesh we'll override with
    // primColorTextureGroupId if needed.

    // Check for color according to the order of preference. (Preference order is vertex, point, then prim.
    // We don't attempt to do any blending of color across attribute types. If we
    // do that in the future, we'll need to redo this.

    // Is there a color attribute on vertices? If so, append a colorgroup id. 
    // then loop through prims and get the colors on their vertices. Check if those are already
    // listed, and if so, point to the index of that color in the colorgroup for this prim/vertex.

    GA_Attribute *attrib;
    GA_AttributeOwner myOwner;
    GA_TypeInfo typeinfo;
    bool hasColor = false;
    GA_ROHandleV3 Cd_h;
    GA_AttributeOwner owner_precedence[] = {
        GA_ATTRIB_VERTEX,
        GA_ATTRIB_POINT,
        GA_ATTRIB_PRIMITIVE,
        GA_ATTRIB_DETAIL
    };
    for (GA_AttributeOwner owner : owner_precedence) {
        Cd_h.bind(gdp, owner, "Cd");
        if (Cd_h.isValid()) {
            myOwner = owner;
            LOG_DEBUG(false, "We have color as a " + std::to_string(owner) + " attribute");
            break;
        }
    }
    
    if (!Cd_h.isValid()) {
        LOG_DEBUG(this->debug, "No color on the model.");
        LOG_DEBUG(this->debug, "Exiting saveColors");
        return ErrorCode::SUCCESS;
    }

    this->colorgroupOutput.append("<m:colorgroup id=\"" + std::to_string(this->resourceId) + "\">\n");
    this->colorgroupId = this->resourceId;
    ++this->resourceId;
    // Add this colorgroup if it isn't already there
    this->colorsByGroup.emplace(this->colorgroupId, SOP_Save3mf::ColorGroup());
    LOG_DEBUG(this->debug, "We just added colorgroupId " << this->colorgroupId << " to the data structure");

    UT_Vector3 color;
    switch (myOwner) {
    case GA_ATTRIB_VERTEX:
    {
        LOG_DEBUG(this->debug, "This is a VERTEX attribute");
        this->colorType = ColorTypes::VERTEX;
        GA_Size numPrims = gdp->getNumPrimitives();
        LOG_DEBUG(false, "We have " << numPrims << " primitives.");
        for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
            GA_Index pIndex = gdp->primitiveIndex(it.getOffset());
            const GA_Primitive *primPtr = gdp->getPrimitive(it.getOffset());
            GA_Size numVerts = primPtr->getVertexCount();
            //LOG_DEBUG(this->debug, "    There are " + std::to_string(numVerts) + " vertices on this prim.");
            if (numVerts != 3) {
                LOG_DEBUG(this->debug, "Error: Primitives MUST be triangles.");
                std::cerr << "Error: Primitives MUST be triangles." << std::endl;
                return ErrorCode::BAD_GEO;
            }
            //LOG_DEBUG(this->debug, "Prim #" + std::to_string(pIndex));
            const GA_OffsetListRef vertices = gdp->getPrimitiveVertexList(it.getOffset());
            for (int localVert = 0; localVert < 3; localVert++) {
                GA_Offset vOffset = vertices[localVert];
                color = Cd_h.get(vOffset);
                std::array<float, 3> standardColor = {color.x(), color.y(), color.z()};
                std::string converted = convertColor(standardColor, this->convertSRGB);
                bool isNew;
                int colorIndex = getOrAddColor(this->colorsByGroup[this->colorgroupId], converted, pIndex, localVert, isNew);
                
                LOG_DEBUG(this->debug, "prim " << pIndex << " local vert " << localVert << " color " << converted << " index " << colorIndex << " isNew " << isNew);
                if (isNew) {
                    this->colorgroupOutput.append("  <m:color color=\"#");
                    this->colorgroupOutput.append(converted);
                    this->colorgroupOutput.append("\"/>\n");
                    //this->colorsByGroup->colorIndices[primIndex[vOffset] = colorIndex;
                }
            }
        }
        break;
    }
    case GA_ATTRIB_POINT:
    {
        LOG_DEBUG(this->debug, "This is a point attribute");
        this->colorType = ColorTypes::POINT;
        for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
            GA_Offset primOffset = *it;
            GA_Index pIndex = gdp->primitiveIndex(primOffset);
            const GA_Primitive *prim = gdp->getPrimitive(primOffset);
            
            for (int localVert = 0; localVert < 3; localVert++) {
                GA_Offset vertOffset = prim->getVertexOffset(localVert);
                GA_Offset pointOffset = gdp->vertexPoint(vertOffset); // get the point for this vertex
                color = Cd_h.get(pointOffset); // look up color by point offset
                
                std::array<float, 3> standardColor = {color.x(), color.y(), color.z()};
                std::string converted = convertColor(standardColor, this->convertSRGB);
                bool isNew;
                int colorIndex = getOrAddColor(this->colorsByGroup[this->colorgroupId], converted, pIndex, localVert, isNew);
                LOG_DEBUG(this->debug, "prim " << pIndex << " local vert " << localVert << " color " << converted << " index " << colorIndex << " isNew " << isNew);
                if (isNew) {
                    this->colorgroupOutput.append("  <m:color color=\"#");
                    this->colorgroupOutput.append(converted);
                    this->colorgroupOutput.append("\"/>\n");
                }
            }
        }
        break;
    }
    case GA_ATTRIB_PRIMITIVE:
    {
       LOG_DEBUG(this->debug, "This is a prim attribute");
        this->colorType = ColorTypes::PRIM;
        for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
            GA_Offset offset = *it;
            color = Cd_h.get(offset);
            std::array<float, 3> standardColor;
            //LOG_DEBUG(this->debug, "Prim Offset " + std::to_string(offset)
                //+ " Color R:" + std::to_string(color.x())
                //+ " G:" + std::to_string(color.y())
                //+ " B:" + std::to_string(color.z()));
            standardColor = {color.x(), color.y(), color.z()};
            std::string converted = convertColor(standardColor, this->convertSRGB);
            GA_Index pIndex = gdp->primitiveIndex(offset);
            bool isNew;
            int colorIndex = getOrAddColor(this->colorsByGroup[this->colorgroupId], converted, pIndex, 0, isNew);
            LOG_DEBUG(this->debug, "prim " << pIndex << " local vert " << 0 << " ('cause this is a prim) color " << converted << " index " << colorIndex << " new " << isNew);
            
            if (isNew) {
                this->colorgroupOutput.append("  <m:color color=\"#");
                this->colorgroupOutput.append(converted);
                this->colorgroupOutput.append("\"/>\n");
            }
        }
        break;
    }
    case GA_ATTRIB_DETAIL:
    {
        LOG_DEBUG(this->debug, "This is a detail attribute");
        this->colorType = ColorTypes::DETAIL;
        color = Cd_h.get(0);
        std::array<float, 3> standardColor;
        //LOG_DEB*G(this->debug, "Detail Color R:" + std::to_string(color.x())
                //+ " G:" + std::to_string(color.y())
                //+ " B:" + std::to_string(color.z()));
        standardColor = {color.x(), color.y(), color.z()};
        std::string converted = convertColor(standardColor, this->convertSRGB);

        this->colorgroupOutput.append("  <m:color color=\"#");
        this->colorgroupOutput.append(converted);
        this->colorgroupOutput.append("\"/>\n");
        // Make the default color for the part be the detail color, since that covers the whole part
        this->defaultColorResource = this->colorgroupId;
        break;
    }
    }
    this->colorgroupOutput.append("</m:colorgroup>\n");

    LOG_DEBUG(this->debug, "Exiting saveColors");

    return ErrorCode::SUCCESS;
}


//
// Base materials (3mf Core Specification, chapter 5), from the Material Attribute (by default base_material), a
// string primitive attribute naming each triangle's material. An empty name means no material. Each distinct name
// becomes one <base> of a single <basematerials> group, in the order the names first appear, with its display
// color from the base_displaycolor primitive attribute (linear, encoded as sRGB with Convert sRGB, as colors are),
// or else mid-gray. Base material names SHOULD be unique (Core Specification), so triangles with the same name
// share one <base>, and if they give it different display colors, the first is used, with a warning.
//
// A triangle with a material and something over it (a color, a texture, layers) is written as multiproperties, the
// material first (saveMultiproperties()).
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::saveBaseMaterials(const GU_Detail* gdp) {
    LOG_DEBUG(this->debug, "Entering saveBaseMaterials");
    if (this->materialAttrib.empty()) {
        return ErrorCode::SUCCESS;
    }
    const GA_Attribute* attr = gdp->findPrimitiveAttribute(this->materialAttrib.c_str());
    if (attr == nullptr) {
        LOG_DEBUG(this->debug, "No " << this->materialAttrib << " primitive attribute, so no base materials");
        return ErrorCode::SUCCESS;
    }
    GA_ROHandleS name_h(attr);
    if (!name_h.isValid()) {
        this->saveWarning("The Material Attribute '" + this->materialAttrib + "' isn't a string attribute, so no "
            "base materials were written. It needs to be a string primitive attribute naming each triangle's "
            "material, e.g. s@" + this->materialAttrib + " = \"PA12\";");
        return ErrorCode::SUCCESS;
    }
    GA_ROHandleV3 color_h(gdp, GA_ATTRIB_PRIMITIVE, "base_displaycolor");

    const GA_Size numPrims = gdp->getNumPrimitives();
    this->primBase.assign(static_cast<size_t>(numPrims), -1);
    std::unordered_map<std::string, int> indexOf;
    std::string conflictName;   // a material given two display colors, for the warning
    GA_Size withMaterial = 0;
    GA_Size numPolys = 0;
    for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
        // Triangles only: volumes can carry base_material too (Read3mf gives it to material mixture volumes), but
        // those are written as <v:composite> materials, not surface ones
        if (gdp->getPrimitive(*it)->getTypeId() != GA_PRIMPOLY) {
            continue;
        }
        ++numPolys;
        const UT_StringHolder &n = name_h.get(*it);
        if (!n.isstring()) {
            continue;
        }
        const std::string name = n.toStdString();
        std::array<float, 3> display = {0.5f, 0.5f, 0.5f};
        if (color_h.isValid()) {
            const UT_Vector3 c = color_h.get(*it);
            display = {c.x(), c.y(), c.z()};
        }
        const std::string hex = convertColor(display, this->convertSRGB);
        int index;
        auto found = indexOf.find(name);
        if (found == indexOf.end()) {
            index = static_cast<int>(this->baseMaterials.size());
            indexOf[name] = index;
            this->baseMaterials.push_back({name, hex});
        } else {
            index = found->second;
            if (this->baseMaterials[index].color != hex && conflictName.empty()) {
                conflictName = name;
            }
        }
        this->primBase[gdp->primitiveIndex(*it)] = index;
        ++withMaterial;
    }
    if (this->baseMaterials.empty()) {
        LOG_DEBUG(this->debug, "The " << this->materialAttrib << " attribute is empty everywhere");
        return ErrorCode::SUCCESS;
    }
    if (!conflictName.empty()) {
        this->saveWarning("Triangles with the base material '" + conflictName + "' (and perhaps others) have "
            "different base_displaycolor values, but a material has one display color: the first triangle's was "
            "used.");
    }
    // Volumes are written separately, so only the triangles count here
    this->allPrimsHaveBase = (withMaterial == numPolys);

    // The resource id of the base group, before the multiproperties that refer to it (saveMultiproperties())
    this->baseGroupId = this->resourceId++;

    // Write them
    this->baseMaterialOutput.append("<basematerials id=\"" + std::to_string(this->baseGroupId) + "\">\n");
    for (const BaseMaterial &b : this->baseMaterials) {
        this->baseMaterialOutput.append("  <base name=\"" + xmlEscape(b.name) + "\" displaycolor=\"#" + b.color + "\"/>\n");
    }
    this->baseMaterialOutput.append("</basematerials>\n");
    LOG_DEBUG(this->debug, "Wrote " << this->baseMaterials.size() << " base materials");
    return ErrorCode::SUCCESS;
}


//
// Layered surface properties from attributes (saveLayers() reads them; saveMultiproperties() writes them):
//
//   layers           primitive string   the layers' kinds, bottom to top, separated by spaces: color or texture,
//                                       e.g. "color texture". Over the triangle's base material, if it has one.
//   layer<k>_Cd      vertex, point, primitive or detail vector: color layer k's color, linear (k counts from 0)
//   layer<k>_alpha   vertex, point, primitive or detail float: color layer k's coverage (1 if there's none)
//   layer<k>_texture primitive or detail string: texture layer k's image file (PNG or JPEG); its alpha says where
//                                       the layer covers what's beneath
//   layer<k>_uv      vertex or point vector: texture layer k's uvs. A stack with a single texture layer can use uv.
//
// A triangle with layers takes its surface properties from them alone: its Cd and any shader texture or base color
// are ignored (saveTextures() skips its shader, and warns). A stack of one layer and no material is written as that layer's group
// on the triangle; anything more as multiproperties (3mf Materials Extension, chapter 5), which allows at most one
// color layer. Color layers go into a colorgroup of their own (with alpha), texture layers into a texture2dgroup per
// image file. The groups are written here (layerColorOutput, layerTextureOutput); the stacks go in primLayers.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::saveLayers(const GU_Detail* gdp) {
    LOG_DEBUG(this->debug, "Entering saveLayers");
    const GA_Attribute* layersAttr = gdp->findPrimitiveAttribute("layers");
    if (layersAttr == nullptr) {
        return ErrorCode::SUCCESS;
    }
    GA_ROHandleS layers_h(layersAttr);
    if (!layers_h.isValid()) {
        this->saveWarning("The 'layers' attribute isn't a string attribute, so it was ignored. It needs to be a string "
            "primitive attribute listing each triangle's layers, bottom to top, e.g. s@layers = \"color texture\";");
        return ErrorCode::SUCCESS;
    }

    // Attributes, found once by name: the first class that has one, in the order given (as Cd: vertex first)
    struct Found {
        const GA_Attribute* attr = nullptr;
        GA_AttributeOwner   owner = GA_ATTRIB_INVALID;
    };
    std::map<std::string, Found> found;
    auto findAttrib = [&](const std::string& name, std::initializer_list<GA_AttributeOwner> owners) -> Found {
        const std::string key = name + "/" + std::to_string(owners.size());
        auto it = found.find(key);
        if (it != found.end()) {
            return it->second;
        }
        Found f;
        for (GA_AttributeOwner owner : owners) {
            const GA_Attribute* a = gdp->findAttribute(owner, name.c_str());
            if (a != nullptr) {
                f.attr = a;
                f.owner = owner;
                break;
            }
        }
        found[key] = f;
        return f;
    };
    // The element an attribute of a class holds for a vertex of a primitive
    auto elementOf = [&](GA_AttributeOwner owner, GA_Offset primOff, GA_Offset vtxOff) -> GA_Offset {
        switch (owner) {
        case GA_ATTRIB_VERTEX:      return vtxOff;
        case GA_ATTRIB_POINT:       return gdp->vertexPoint(vtxOff);
        case GA_ATTRIB_PRIMITIVE:   return primOff;
        default:                    return GA_Offset(0);    // detail
        }
    };
    // A color as written, with its alpha (as two more hex digits) when it isn't fully opaque
    auto colorText = [&](const UT_Vector3& c, float alpha) -> std::string {
        std::string hex = convertColor({c.x(), c.y(), c.z()}, this->convertSRGB);
        int a = 0;
        if (alpha >= 1.0f) {
            a = 255;
        } else if (alpha > 0.0f) {
            a = std::min(255, static_cast<int>(alpha * 255.0f + 0.5f));
        }
        if (a < 255) {
            std::stringstream st;
            st << std::hex << std::uppercase << std::setfill('0') << std::setw(2) << a;
            hex += st.str();
        }
        return hex;
    };

    // The colorgroup of color layers: color -> index
    std::unordered_map<std::string, int> layerColors;
    // A texture2dgroup per image file of texture layers, in the order they first appear
    struct LayerTextureGroup {
        int             id = -1;
        int             textureId = -1;
        std::string     coords;
        int             count = 0;
    };
    std::map<std::string, size_t> textureGroupIndex;
    std::vector<LayerTextureGroup> textureGroups;

    for (GA_Iterator it(gdp->getPrimitiveRange()); !it.atEnd(); ++it) {
        const GA_Offset primOff = *it;
        const GA_Primitive* prim = gdp->getPrimitive(primOff);
        if (prim->getTypeId() != GA_PRIMPOLY || prim->getVertexCount() != 3) {
            continue; // Volumes are written separately; other polygons stop the save elsewhere
        }
        const UT_StringHolder& text = layers_h.get(primOff);
        if (!text.isstring()) {
            continue;
        }
        std::vector<std::string> kinds;
        {
            std::istringstream words(text.toStdString());
            std::string word;
            while (words >> word) {
                kinds.push_back(word);
            }
        }
        if (kinds.empty()) {
            continue;
        }
        const GA_Index primIndex = gdp->primitiveIndex(primOff);
        const std::string where = "Primitive " + std::to_string(primIndex) + " (layers \"" + text.toStdString() + "\")";
        const size_t textureLayers = std::count(kinds.begin(), kinds.end(), std::string("texture"));

        LayerStack stack;
        int colorLayers = 0;
        for (size_t k = 0; k < kinds.size(); ++k) {
            const std::string prefix = "layer" + std::to_string(k) + "_";
            std::array<int, 3> indices = {0, 0, 0};
            if (kinds[k] == "color") {
                if (++colorLayers > 1) {
                    this->saveError(where + " has more than one color layer. A 3mf multiproperties stack can hold "
                        "only one (3mf Materials Extension); combine the colors into one layer, or make one of them "
                        "a texture.");
                    return ErrorCode::BAD_GEO;
                }
                const Found c = findAttrib(prefix + "Cd", {GA_ATTRIB_VERTEX, GA_ATTRIB_POINT, GA_ATTRIB_PRIMITIVE,
                                                           GA_ATTRIB_DETAIL});
                GA_ROHandleV3 c_h(c.attr);
                if (c.attr == nullptr || !c_h.isValid()) {
                    this->saveError(where + ": layer " + std::to_string(k) + " is a color layer, but there's no "
                        "vector attribute '" + prefix + "Cd' for its color (vertex, point, primitive or detail).");
                    return ErrorCode::BAD_GEO;
                }
                const Found a = findAttrib(prefix + "alpha", {GA_ATTRIB_VERTEX, GA_ATTRIB_POINT, GA_ATTRIB_PRIMITIVE,
                                                              GA_ATTRIB_DETAIL});
                GA_ROHandleF a_h(a.attr);
                if (a.attr != nullptr && !a_h.isValid()) {
                    this->saveError(where + ": the attribute '" + prefix + "alpha' isn't a float attribute.");
                    return ErrorCode::BAD_GEO;
                }
                if (this->layerColorGroupId < 0) {
                    this->layerColorGroupId = this->resourceId++;
                }
                for (int v = 0; v < 3; ++v) {
                    const GA_Offset vtx = prim->getVertexOffset(v);
                    const UT_Vector3 color = c_h.get(elementOf(c.owner, primOff, vtx));
                    const float alpha = (a.attr != nullptr) ? a_h.get(elementOf(a.owner, primOff, vtx)) : 1.0f;
                    const std::string hex = colorText(color, alpha);
                    auto known = layerColors.find(hex);
                    if (known == layerColors.end()) {
                        indices[v] = static_cast<int>(layerColors.size());
                        layerColors[hex] = indices[v];
                        this->layerColorOutput.append("  <m:color color=\"#" + hex + "\"/>\n");
                    } else {
                        indices[v] = known->second;
                    }
                }
                stack.groups.push_back(this->layerColorGroupId);
            } else if (kinds[k] == "texture") {
                // The image file
                const Found t = findAttrib(prefix + "texture", {GA_ATTRIB_PRIMITIVE, GA_ATTRIB_DETAIL});
                GA_ROHandleS t_h(t.attr);
                if (t.attr == nullptr || !t_h.isValid()) {
                    this->saveError(where + ": layer " + std::to_string(k) + " is a texture layer, but there's no "
                        "string attribute '" + prefix + "texture' naming its image file (primitive or detail).");
                    return ErrorCode::BAD_GEO;
                }
                UT_String expanded(UT_String::ALWAYS_DEEP, t_h.get(elementOf(t.owner, primOff, GA_INVALID_OFFSET)).c_str());
                expanded.expandVariables();     // e.g. $HIP
                const std::string path = expanded.toStdString();
                if (path.empty()) {
                    this->saveError(where + ": the '" + prefix + "texture' attribute is empty, so texture layer "
                        + std::to_string(k) + " has no image file.");
                    return ErrorCode::BAD_GEO;
                }
                const std::string suffix = return_lower(fs::path(path).extension().string());
                if (suffix != ".png" && suffix != ".jpg" && suffix != ".jpeg") {
                    this->saveError(where + ": the texture '" + path + "' isn't a PNG or JPEG file, the formats "
                        "3mf allows.");
                    return ErrorCode::BAD_GEO;
                }
                if (path.rfind("opdef:", 0) != 0 && !fs::exists(fs::path(path))) {
                    this->saveError(where + ": the texture file '" + path + "' doesn't exist.");
                    return ErrorCode::BAD_GEO;
                }
                // Its uvs: layer<k>_uv, or with a single texture layer, uv
                Found u = findAttrib(prefix + "uv", {GA_ATTRIB_VERTEX, GA_ATTRIB_POINT});
                if (u.attr == nullptr && textureLayers == 1) {
                    u = findAttrib("uv", {GA_ATTRIB_VERTEX, GA_ATTRIB_POINT});
                }
                // Houdini's UV nodes make uv a 3-float vector, Read3mf a 2-float one: take u and v from either
                GA_ROHandleV3 u3_h;
                GA_ROHandleV2 u2_h;
                if (u.attr != nullptr && u.attr->getTupleSize() >= 3) {
                    u3_h.bind(u.attr);
                } else if (u.attr != nullptr) {
                    u2_h.bind(u.attr);
                }
                if (u.attr == nullptr || !(u3_h.isValid() || u2_h.isValid())) {
                    this->saveError(where + ": texture layer " + std::to_string(k) + " has no uvs. Give it a vertex "
                        "or point attribute '" + prefix + "uv'" + (textureLayers == 1 ? std::string(" (or uv)") : "")
                        + ".");
                    return ErrorCode::BAD_GEO;
                }
                // Its texture2dgroup
                auto known = textureGroupIndex.find(path);
                if (known == textureGroupIndex.end()) {
                    LayerTextureGroup g;
                    auto texture = this->primTextDict.find(path);
                    if (texture != this->primTextDict.end()) {
                        g.textureId = texture->second;
                    } else {
                        ErrorCode added = this->addTexture(path, g.textureId);
                        if (added != ErrorCode::SUCCESS) {
                            this->saveError(where + ": the texture '" + path + "' couldn't be added.");
                            return added;
                        }
                    }
                    g.id = this->resourceId++;
                    known = textureGroupIndex.emplace(path, textureGroups.size()).first;
                    textureGroups.push_back(g);
                }
                LayerTextureGroup& group = textureGroups[known->second];
                for (int v = 0; v < 3; ++v) {
                    const GA_Offset vtx = prim->getVertexOffset(v);
                    const GA_Offset element = elementOf(u.owner, primOff, vtx);
                    UT_Vector2 uv;
                    if (u3_h.isValid()) {
                        const UT_Vector3 uvw = u3_h.get(element);
                        uv = UT_Vector2(uvw.x(), uvw.y());
                    } else {
                        uv = u2_h.get(element);
                    }
                    group.coords.append(texCoordText(uv));
                    indices[v] = group.count++;
                }
                stack.groups.push_back(group.id);
            } else {
                this->saveError(where + ": '" + kinds[k] + "' isn't a kind of layer. The layers attribute lists "
                    "color or texture for each layer, bottom to top, separated by spaces.");
                return ErrorCode::BAD_GEO;
            }
            stack.indices.push_back(indices);
        }
        this->primLayers[static_cast<int>(primIndex)] = stack;
    }

    // The groups
    if (this->layerColorGroupId >= 0) {
        this->layerColorOutput = "<m:colorgroup id=\"" + std::to_string(this->layerColorGroupId) + "\">\n"
            + this->layerColorOutput + "</m:colorgroup>\n";
    }
    for (const LayerTextureGroup& g : textureGroups) {
        this->layerTextureOutput.append("<m:texture2dgroup id=\"" + std::to_string(g.id) + "\" texid=\""
            + std::to_string(g.textureId) + "\">\n" + g.coords + "</m:texture2dgroup>\n");
    }
    LOG_DEBUG(this->debug, "Read layers for " << this->primLayers.size() << " triangles: "
        << layerColors.size() << " layer colors, " << textureGroups.size() << " layer textures");
    return ErrorCode::SUCCESS;
}


//
// Multiproperties (3mf Materials Extension, chapter 5): the stacks of triangles with layers (saveLayers()), and of
// triangles with a base material and something over it. For a base material, that's its layers, or else its file
// texture (its texture2dgroup), or else its own color (Cd, or a shader's base color, in its colorgroup). A triangle
// whose color is its material's display color (to the byte, as written) counts as having no color of its own, so a
// file read with Read3mf, which gives such triangles their display color as Cd, is saved back with plain base
// materials. A colorgroup or texture pid on such a triangle would replace the material, not cover it.
//
// One multiproperties group is written per distinct stack (whether it has a material, and the groups of its layers,
// in order), holding each entry (the material's index, then each layer's) once. A stack of one layer without a
// material needs none: the triangle refers to that layer's group directly. Either way, primMulti says what to write
// on the triangle.
//
// Whether every triangle of an object has a material is checked as each object is written (write3mfObjectMesh()),
// since objects are only known then.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::saveMultiproperties(const GU_Detail* gdp) {
    LOG_DEBUG(this->debug, "Entering saveMultiproperties");
    if (this->baseMaterials.empty() && this->primLayers.empty()) {
        return ErrorCode::SUCCESS;
    }

    // The colors of the colorgroup, by index, as written
    std::vector<std::string> groupColors;
    if (this->colorgroupId >= 0) {
        const ColorGroup &group = this->colorsByGroup[this->colorgroupId];
        groupColors.resize(group.colorIndex.size());
        for (const auto &entry : group.colorIndex) {
            if (entry.second >= 0 && entry.second < static_cast<int>(groupColors.size())) {
                groupColors[entry.second] = entry.first;
            }
        }
    }

    const GA_Size numPrims = gdp->getNumPrimitives();
    for (GA_Index i = 0; i < numPrims; ++i) {
        const int base = (i < static_cast<GA_Index>(this->primBase.size())) ? this->primBase[i] : -1;
        auto layered = this->primLayers.find(static_cast<int>(i));
        if (base < 0 && layered == this->primLayers.end()) {
            continue;
        }
        // The layers, bottom to top: each one's group, and its index into that group at each of the triangle's
        // vertices (in the primitive's own vertex order)
        std::vector<int> layerGroups;
        std::vector<std::array<int, 3>> layerIndices;
        if (layered != this->primLayers.end()) {
            layerGroups = layered->second.groups;
            layerIndices = layered->second.indices;
        } else {
            // A base material and what's over it, if anything: a file texture comes first, then a shader's base
            // color, then Cd, as for triangles without a material (write3mfObjectMesh())
            auto tex = this->hasFileTexture && i < static_cast<GA_Index>(this->primTexts.size())
                && this->primTexts[i] >= 0 ? this->primTextGroup.find(static_cast<int>(i)) : this->primTextGroup.end();
            if (tex != this->primTextGroup.end()) {
                // A file texture: its texture2dgroup, and the tex2coords saveTextures() wrote for this triangle.
                // Those are recorded in the order the triangle is written with Flip Normals, so put them back in the
                // primitive's own order; the vertices are reordered for the winding when the triangle is written.
                auto coords = this->primTextCoords.find(static_cast<int>(i));
                if (coords == this->primTextCoords.end()) {
                    this->saveError("No texture coordinates were recorded for primitive " + std::to_string(i)
                        + ", which has a file texture.");
                    return ErrorCode::BAD_GEO;
                }
                std::array<int, 3> c = coords->second;
                if (this->flip) {
                    std::swap(c[0], c[2]);
                }
                layerGroups.push_back(tex->second);
                layerIndices.push_back(c);
            } else {
                // The triangle's own color, if any: its colorgroup and the color index of each vertex
                int group = -1;
                std::array<int, 3> ci = {0, 0, 0};
                std::array<std::string, 3> hex;
                auto pc = this->primColorDict.find(static_cast<int>(i));
                if (pc != this->primColorDict.end()) {
                    group = this->primColorTextureGroupId;
                    ci = {pc->second.index, pc->second.index, pc->second.index};
                    const std::string h = convertColor(pc->second.color, this->convertSRGB);
                    hex = {h, h, h};
                } else if (this->colorType != ColorTypes::NONE && this->colorgroupId >= 0) {
                    group = this->colorgroupId;
                    if (this->colorType == ColorTypes::DETAIL) {
                        ci = {0, 0, 0};
                    } else {
                        const ColorGroup &cg = this->colorsByGroup[this->colorgroupId];
                        auto found = cg.colorIndices.find(static_cast<int>(i));
                        if (found == cg.colorIndices.end()) {
                            continue; // No recorded color: the material alone
                        }
                        ci = found->second;
                        if (this->colorType == ColorTypes::PRIM) {
                            ci = {ci[0], ci[0], ci[0]};
                        }
                    }
                    for (int k = 0; k < 3; ++k) {
                        hex[k] = (ci[k] >= 0 && ci[k] < static_cast<int>(groupColors.size())) ? groupColors[ci[k]] : "";
                    }
                } else {
                    continue; // No color: the material alone
                }
                // The material's own display color counts as no color
                const std::string &display = this->baseMaterials[base].color;
                if (hex[0] == display && hex[1] == display && hex[2] == display) {
                    continue;
                }
                layerGroups.push_back(group);
                layerIndices.push_back(ci);
            }
        }

        // A single layer without a material: the layer's group itself
        const bool hasBase = (base >= 0);
        if (!hasBase && layerGroups.size() == 1) {
            this->primMulti[static_cast<int>(i)] = {layerGroups[0], layerIndices[0][0], layerIndices[0][1],
                                                    layerIndices[0][2]};
            continue;
        }

        // The multiproperties group for this stack: one per distinct stack, in the order they first appear
        MultiGroup* multi = nullptr;
        for (MultiGroup &m : this->multiGroups) {
            if (m.hasBase == hasBase && m.layerGroups == layerGroups) {
                multi = &m;
                break;
            }
        }
        if (multi == nullptr) {
            MultiGroup m;
            m.id = this->resourceId++;
            m.hasBase = hasBase;
            m.layerGroups = layerGroups;
            this->multiGroups.push_back(m);
            multi = &this->multiGroups.back();
            for (int g : layerGroups) {
                if (g == this->colorgroupId) {
                    this->colorgroupUsed = true;
                }
            }
        }
        // An entry (the material, then each layer's index) for each vertex, each distinct entry listed once
        std::array<int, 4> entry;
        entry[0] = multi->id;
        for (int k = 0; k < 3; ++k) {
            std::vector<int> key;
            key.reserve(layerIndices.size() + 1);
            if (hasBase) {
                key.push_back(base);
            }
            for (const std::array<int, 3> &layer : layerIndices) {
                key.push_back(layer[k]);
            }
            auto found = multi->index.find(key);
            if (found == multi->index.end()) {
                const int n = static_cast<int>(multi->entries.size());
                multi->index[key] = n;
                multi->entries.push_back(key);
                entry[k + 1] = n;
            } else {
                entry[k + 1] = found->second;
            }
        }
        this->primMulti[static_cast<int>(i)] = entry;
    }

    // Write them
    auto joined = [](const std::vector<int>& values) {
        std::string text;
        for (size_t k = 0; k < values.size(); ++k) {
            text += (k > 0 ? " " : "") + std::to_string(values[k]);
        }
        return text;
    };
    for (const MultiGroup &m : this->multiGroups) {
        std::vector<int> pids;
        if (m.hasBase) {
            pids.push_back(this->baseGroupId);
        }
        pids.insert(pids.end(), m.layerGroups.begin(), m.layerGroups.end());
        this->multiOutput.append("<m:multiproperties id=\"" + std::to_string(m.id) + "\" pids=\""
            + joined(pids) + "\">\n");
        for (const std::vector<int> &e : m.entries) {
            this->multiOutput.append("  <m:multi pindices=\"" + joined(e) + "\"/>\n");
        }
        this->multiOutput.append("</m:multiproperties>\n");
    }
    LOG_DEBUG(this->debug, "Wrote " << this->multiGroups.size() << " multiproperties groups");
    return ErrorCode::SUCCESS;
}


//
// Check if we need to create a default color group. If so, populate it with a
// default color.
//
void
SOP_Save3mf::defaultColor(const GU_Detail* gdp) {
    LOG_DEBUG(this->debug, "Entering defaultColor");

    // Every primitive has a base material, which is each object's default property, so nothing would use it
    if (this->allPrimsHaveBase) {
        LOG_DEBUG(this->debug, "Every primitive has a base material, so no default color group");
        return;
    }
    if (this->colorType == ColorTypes::NONE
        || this->defaultColorResource == -1) {
        LOG_DEBUG(this->debug, "Making a default color group");
        {
            std::stringstream st;
            st << "<m:colorgroup id=\"" << this->resourceId << "\">\n";
            this->defaultColorOutput.append(st.str());
        }
        this->defaultColorResource = this->resourceId;
        // Leave colorgroupId alone since regular color objects will use it and not this last default color group
        ++this->resourceId;
        {
            std::stringstream st;
            st << " <m:color color=\"#";
            st << std::hex << std::uppercase << std::setfill('0');
            st << std::setw(2) << DEFAULT_COLOR[0];
            st << std::setw(2) << DEFAULT_COLOR[1];
            st << std::setw(2) << DEFAULT_COLOR[2];
            st << "\"/>\n";
            st << "</m:colorgroup>\n";
            this->defaultColorOutput.append(st.str());
        }
    }
    return;
}


//
// Add the header to the 3mf model.model file.
//
void
SOP_Save3mf::writeHeader(bool material_ext, bool boolean_ext, bool production_ext, bool volumetric_ext,
                         bool volumetric_required) {

    LOG_DEBUG(this->debug, "In writeHeader");
    this->modelOutput.append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    this->modelOutput.append("<model unit=\"millimeter\" xml:lang=\"en-US\""); // ToDo: put in mechanism for other units
    if (material_ext) { // Should this really come before the core specification?
        this->modelOutput.append(" xmlns:m=\"http://schemas.microsoft.com/3dmanufacturing/material/2015/02\"");
    }
    this->modelOutput.append(" xmlns=\"http://schemas.microsoft.com/3dmanufacturing/core/2015/02\"");
    if (boolean_ext) {
        this->modelOutput.append(" xmlns:o=\"http://www.hp.com/schemas/3dmanufacturing/booleanoperations/2021/02\"");
    }
    if (production_ext) {
        this->modelOutput.append(" xmlns:p=\"http://schemas.microsoft.com/3dmanufacturing/production/2015/06\"");
    }
    if (volumetric_ext) {
        this->modelOutput.append(" xmlns:v=\"http://schemas.3mf.io/3dmanufacturing/volumetric/2022/01\"");
    }
    // The namespaces of volumetric properties: a property's name MUST be prefixed with a namespace declared on
    // <model> (3mf Volumetric Extension, 5.2.4)
    for (const auto &entry : this->propertyPrefixes) {
        this->modelOutput.append(" xmlns:" + entry.second + "=\"" + xmlEscape(entry.first) + "\"");
    }
    if (volumetric_ext && volumetric_required) {
        // A file with level sets MUST mark the Volumetric Extension as required (3mf Volumetric Extension, 1):
        // a consumer that doesn't understand it would otherwise leave those objects out. So does a file with a
        // required property (buildModel()).
        this->modelOutput.append(" requiredextensions=\"v\"");
    }
    this->modelOutput.append(">\n");
    if (!this->title.empty()) {
        this->modelOutput.append("<metadata name=\"Title\">");
        this->modelOutput.append(xmlEscape(this->title));
        this->modelOutput.append("</metadata>\n");
    }
    this->modelOutput.append("<metadata name=\"Application\">");
    this->modelOutput.append("Houdini 3MF Export ");
    this->modelOutput.append(EXPORTER_VERSION);
    this->modelOutput.append("</metadata>\n");
    if (!this->description.empty()) {
        this->modelOutput.append("<metadata name=\"Description\">");
        this->modelOutput.append(xmlEscape(this->description));
        this->modelOutput.append("</metadata>\n");
    }
    if (!this->designer.empty()) {
        this->modelOutput.append("<metadata name=\"Designer\">");
        this->modelOutput.append(xmlEscape(this->designer));
        this->modelOutput.append("</metadata>\n");
    }
    // The other metadata names the 3mf Core Specification defines, each written only if it's set.
    auto optionalMetadata = [&](const char* name, const std::string& value) {
        if (!value.empty()) {
            this->modelOutput.append(std::string("<metadata name=\"") + name + "\">");
            this->modelOutput.append(xmlEscape(value));
            this->modelOutput.append("</metadata>\n");
        }
    };
    optionalMetadata("Copyright", this->copyright);
    optionalMetadata("LicenseTerms", this->licenseterms);
    optionalMetadata("Rating", this->rating);
    optionalMetadata("CreationDate", this->creationdate);
    this->modelOutput.append("<metadata name=\"ModificationDate\">");
    this->modelOutput.append(generateISOTimestamp());
    this->modelOutput.append("</metadata>\n");

    LOG_DEBUG(this->debug, "Exiting writeHeader");

    return;
}


//
// Fix the internal opdef filenames into something we can use in an export.
//
bool
extractOpdefTexture(const UT_String &opdef_path, const UT_String &out_path) {

    FS_Reader reader(opdef_path);
    if (!reader.isGood()) {
        std::cerr << "Error: Could not open opdef path: " << opdef_path << std::endl;
        return false;
    }

    std::ofstream out(out_path.c_str(), std::ios::binary);
    if (!out.is_open()) {
        std::cerr << "Error: Could not open output path: " << out_path << std::endl;
        return false;
    }

    UT_IStream *stream = reader.getStream();
    char buf[4096];
    while (!stream->isEof()) {
        exint bytesRead = stream->bread(buf, sizeof(buf));
        if (bytesRead > 0) {
            out.write(buf, bytesRead);
            if (!out.good()) {
                std::cerr << "Error: Failed writing to output file: " << out_path << std::endl;
                return false;
            }
        } else if (bytesRead < 0) {
            std::cerr << "Error: Failed reading from opdef stream: " << opdef_path << std::endl;
            return false;
        }
    }

    out.close();
    if (!out.good()) {
        std::cerr << "Error: Failed closing output file: " << out_path << std::endl;
        return false;
    }

    return true;
}

//
// Create all the files needed for the 3mf archive and then call a function to zip them up.
// For each file we create a temporary one first and then zip them together. This proved
// easier than trying to write the content directly to the archive. The accumulated
// modelOutput string gets pushed here to the 3dmodel.model file. The files we create are
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::doOutput() {

    LOG_DEBUG(this->debug, "In doOutput");

    std::ostream *sp;
    std::string tmp_path = this->tmpDir; // set in cookMySop(); level sets have already put their images there

    // The file that describes all the kinds of contents we can have.
    std::string contenttypesFile = "[Content_Types].xml";
    std::string str_contenttypes =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?> "
        "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\"> "
        "<Default Extension=\"jpeg\" ContentType=\"image/jpeg\"/> "
        "<Default Extension=\"jpg\" ContentType=\"image/jpeg\"/> "
        "<Default Extension=\"model\" ContentType=\"application/vnd.ms-package.3dmanufacturing-3dmodel+xml\"/> "
        "<Default Extension=\"png\" ContentType=\"image/png\"/> "
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/> "
        "<Default Extension=\"texture\" ContentType=\"application/vnd.ms-package.3dmanufacturing-3dmodeltexture\"/> "
        "<Default Extension=\"xml\" ContentType=\"application/xml\"/></Types>";
    if (!createIntermediateDirectories(tmp_path + contenttypesFile)) {
        std::cerr << "Error: Could not create path " << tmp_path + contenttypesFile << std::endl;
        return ErrorCode::ZIP_FAILURE;
    }
    FS_Writer contentWriter((tmp_path + contenttypesFile).c_str());
    this->files_to_add.push_back({tmp_path + contenttypesFile, contenttypesFile});
    sp = contentWriter.getStream();
    if (sp == nullptr) {
        std::cerr << "Error: Unable to create writable content types file: " << tmp_path + contenttypesFile << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::FILE_FAILURE;
    }
    (*sp) << str_contenttypes;
    contentWriter.close();

    // Top-level relationships file
    std::string relsFile = "_rels/.rels";
    std::string str_rels =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?> "
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"> "
        "<Relationship Target=\"/3D/3dmodel.model\" Id=\"rel45876482\" "
        "Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel\" /> "
        "</Relationships>";
    if (!createIntermediateDirectories(tmp_path + relsFile)) {
        std::cerr << "Error: Could not create path " << tmp_path + relsFile << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::ZIP_FAILURE;
    }
    FS_Writer relsWriter((tmp_path + relsFile).c_str());
    this->files_to_add.push_back({tmp_path + relsFile, relsFile});
    sp = relsWriter.getStream();
    if (sp == nullptr) {
        std::cerr << "Error: Unable to create writable relations file: " << tmp_path + relsFile << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::FILE_FAILURE;
    }
    (*sp) << str_rels;
    relsWriter.close();

    // Relationships for the 3dmodel file — includes production extension and textures
    int id = 45876484;
    std::string textRelsFile = "3D/_rels/3dmodel.model.rels";
    std::string str_textRels =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        // Declare the production extension as shouldunderstand
        // I believe this means that parsers that don't understand the production format can safely
        // ignore the UUIDs in the file, but those that do understand will have the extension
        // properly declared.              
        "<Relationship Target=\"http://schemas.microsoft.com/3dmanufacturing/production/2015/06\" "
        "Id=\"rel_production\" "
        "Type=\"http://schemas.openxmlformats.org/package/2006/relationships/shouldunderstand\"/>";

    for (const auto& pair : this->primTextDict) {
        std::string texturePath = pair.first;
        std::string rewritten = std::string("3D/Texture/") + this->primTextRewriteDict[texturePath];
        LOG_DEBUG(false, std::string("Looking at texture ") + texturePath);
        LOG_DEBUG(false, std::string("     Will try to move it to ") + tmp_path + rewritten);
        if (!createIntermediateDirectories(tmp_path + rewritten)) {
            std::cerr << "Error: Could not create path " << tmp_path + rewritten << std::endl;
            cleanupFiles(tmp_path, this->debugfiles);
            return ErrorCode::ZIP_FAILURE;
        }
        
        std::string resolvedTexturePath = texturePath;
        LOG_DEBUG(this->debug, "Starting with resolved TexturePath " << resolvedTexturePath);
        if (texturePath.rfind("opdef:", 0) == 0) {
            LOG_DEBUG(this->debug, "Found opdef");
            std::string tempTexPath = tmp_path + "extracted_texture_" 
                + this->primTextRewriteDict[texturePath];
            UT_String utSrc(texturePath.c_str());
            UT_String utDst(tempTexPath.c_str());
            if (!extractOpdefTexture(utSrc, utDst)) {
                std::cerr << "Error: Could not extract opdef texture: " << texturePath << std::endl;
                cleanupFiles(tmp_path, this->debugfiles);
                return ErrorCode::FILE_FAILURE;
            }
            resolvedTexturePath = tempTexPath;
            LOG_DEBUG(this->debug, "Now resolvedTexturePath is " << resolvedTexturePath);
        }
    
        try {
            fs::copy(resolvedTexturePath, tmp_path + rewritten, fs::copy_options::overwrite_existing);
        } catch (const fs::filesystem_error& e) {
            std::cerr << "Error: Filesystem error during copy of texture file: " << e.what() << std::endl;
            cleanupFiles(tmp_path, this->debugfiles);
            return ErrorCode::FILE_FAILURE;
        } catch (const std::exception& e) {
            std::cerr << "Error: Exception during copy of texture file: " << e.what() << std::endl;
            cleanupFiles(tmp_path, this->debugfiles);
            return ErrorCode::FILE_FAILURE;
        }
        this->files_to_add.push_back({tmp_path + rewritten, rewritten});
        // BUG FIX: texture Target should be relative path within archive, not full tmp_path
        str_textRels.append(
            "<Relationship Target=\"/" + rewritten + "\""
            + " Id=\"rel" + std::to_string(id)
            + "\" Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dtexture\" />");
        ++id;
        LOG_DEBUG(false, std::string("Texture rels file string is now \n") + str_textRels + "\n");
    }

    // The level sets' image sheets, already written into the temp folder. Each one MUST be associated with the
    // model part by a 3D Texture relationship (3mf Volumetric Extension, 3.2.2).
    for (const std::string& sheet : this->volumeSheets) {
        this->files_to_add.push_back({tmp_path + sheet, sheet});
        str_textRels.append(
            "<Relationship Target=\"/" + sheet + "\""
            + " Id=\"rel" + std::to_string(id)
            + "\" Type=\"http://schemas.microsoft.com/3dmanufacturing/2013/01/3dtexture\" />");
        ++id;
    }

    str_textRels.append("</Relationships>");  // BUG FIX: closing tag was missing!

    if (!createIntermediateDirectories(tmp_path + textRelsFile)) {
        std::cerr << "Error: Could not create path " << tmp_path + textRelsFile << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::ZIP_FAILURE;
    }
    FS_Writer textRelsWriter((tmp_path + textRelsFile).c_str());
    this->files_to_add.push_back({tmp_path + textRelsFile, textRelsFile});
    sp = textRelsWriter.getStream();
    if (sp == nullptr) {
        std::cerr << "Error: Unable to create writable texture relations file: " << tmp_path + textRelsFile << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::FILE_FAILURE;
    }
    (*sp) << str_textRels;
    textRelsWriter.close();

    // The file that contains all our model info
    std::string modelFile = "3D/3dmodel.model";
    if (!createIntermediateDirectories(tmp_path + modelFile)) {
        std::cerr << "Error: Could not create path " << tmp_path + modelFile << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::ZIP_FAILURE;
    }
    FS_Writer modelWriter((tmp_path + modelFile).c_str());
    this->files_to_add.push_back({tmp_path + modelFile, modelFile});
    sp = modelWriter.getStream();
    if (sp == nullptr) {
        std::cerr << "Unable to create writable model file " << tmp_path + modelFile << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::FILE_FAILURE;
    }
    if (this->modelOutput.length() < 20) {
        std::cerr << "Error: model content is null" << std::endl;
        cleanupFiles(tmp_path, this->debugfiles);
        return ErrorCode::BAD_GEO;
    }
    (*sp) << this->modelOutput;
    modelWriter.close();

    for (const auto& entry : this->files_to_add) {
        LOG_DEBUG(false, "Source path is " + entry.source_path);
        LOG_DEBUG(false, "Archive path is " + entry.archive_path);
    }

    // Zip the files into the 3mf file. A failure here (the file open in another program, say, or a folder that
    // can't be written) used to go unreported.
    ErrorCode zipError = save3mfArchive(this->files_to_add);
    cleanupFiles(tmp_path, this->debugfiles);
    if (zipError != ErrorCode::SUCCESS) {
        this->saveError("Unable to write the 3mf file " + this->filename + ". Check that its folder exists and can "
            "be written to, and that the file isn't open in another program.");
        return zipError;
    }

    LOG_DEBUG(this->debug, "Exiting doOutput");
    return ErrorCode::SUCCESS;
}


//
// Take all the files in the list of file entries and put them in a zip archive.
//
SOP_Save3mf::ErrorCode
SOP_Save3mf::save3mfArchive(const std::vector<SOP_Save3mf::FileEntry>& files_to_add) {

    // Setup Compression Parameters
    const int method = Z_DEFLATED;
    const int level = Z_DEFAULT_COMPRESSION;
#ifdef _WIN32
    const uint32_t desired_mode = 0100644; // S_IFREG | 0644 — hardcoded since Windows headers lack S_IFREG
#else
    const mode_t desired_mode = S_IFREG | 0644;
#endif

    zip_fileinfo zfi;
    memset(&zfi, 0, sizeof(zfi)); // Initialize structure memory to zero
    // Hardcode the desired mode into the "external_fa" field, shifted by 16 bits
    // This forces the file to be extracted with the requsted permissions on Linux/Fedora.
    zfi.external_fa = (desired_mode << 16) | 0;

    // Open the ZIP archive
    // The last argument means create/overwrite the file
    zipFile zip = zipOpen(this->filename.c_str(), 0); 
    
    if (zip == nullptr) {
        std::cerr << "Error: Could not create ZIP file " << this->filename << std::endl;
        return ErrorCode::ZIP_FAILURE;
    }
    
    long long id = 45876484; 
    
    for (const auto& entry : files_to_add) {
        // Read the file content from disk
        std::string file_data = readFileToString(entry.source_path);

        if (file_data.empty()) {
            std::cerr << "Warning: Skipping empty or unreadable file: " << entry.source_path << std::endl;
            continue;
        }

        // Open a new entry inside the ZIP archive
        int err = zipOpenNewFileInZip(zip,
            entry.archive_path.c_str(), // Name it will have inside the zip
            &zfi, // optional for date/time
            nullptr, 0, nullptr, 0, // Various extra fields
            nullptr, // File comment
            method, // Compression method
            level // Compression level
        );

        if (err != Z_OK) {
            std::cerr << "Error: Could not open archive entry: " << entry.archive_path << std::endl;
            zipClose(zip, nullptr);
            return ErrorCode::ZIP_FAILURE;
        }

        // Write the file data into the open entry
        err = zipWriteInFileInZip(zip, file_data.data(), file_data.length()); // .length for size in bytes

        if (err != Z_OK) {
            std::cerr << "Error: Failed writing data to archive entry: " << entry.archive_path << std::endl;
            zipCloseFileInZip(zip);
            zipClose(zip, nullptr);
            return ErrorCode::ZIP_FAILURE;
        }

        // Close current entry
        zipCloseFileInZip(zip);
    }

    // Close the zip archive
    // Null here write the central directory, finalizing the zip file
    int err = zipClose(zip, nullptr);

    if (err != Z_OK) {
        std::cerr << "Error: Failed to finalize ZIP archive." << std::endl;
        return ErrorCode::ZIP_FAILURE;
    }

    return ErrorCode::SUCCESS;
}
