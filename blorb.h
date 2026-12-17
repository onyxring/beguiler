#pragma once
#include <string>
#include <vector>
#include <ostream>

// Resource kind, mirroring the blorb usage a file is packaged under.
//   Image   → Pict (PNG/JPEG)  → enum eImages
//   Sound   → Snd  (AIFF)      → enum eSounds
//   Unknown → Data (BINA)      → enum eUnknownAsset  (open catch-all: any file we don't specifically
//                                recognize is still surfaced + packaged as a generic Data resource,
//                                rather than silently dropped. Promote a kind to first-class later.)
enum class AssetKind { Image, Sound, Unknown };

// A single asset discovered in the asset directory
struct BlorbAsset {
    std::string name;        // enum member name, e.g. "priestPng"
    std::string filePath;    // full path to the file
    int         resourceId;  // 1-based, globally sequential across all asset types
    AssetKind   kind;        // which enum / blorb usage this asset belongs to
};

class Blorb {
public:
    // Phase 1 — Asset scan
    // Scan assetDir (non-recursive) for PNG/JPEG/AIFF files.
    // Returns assets sorted by type (pictures first) then name, IDs 1-based.
    std::vector<BlorbAsset> scanAssets(const std::string& assetDir);

    // Build the source text of the `_blorbAssets.bgl` file (a single eAssets enum)
    // in memory. Shared by writeEnumFile (compile mode) and the LSP's virtual-file
    // overlay (editor mode), so both produce identical enums.
    std::string buildEnumSource(const std::vector<BlorbAsset>& assets,
                                const std::string& sourceFileName);

    // Write _blorbAssets.bgl containing a single eAssets enum.
    // outputBglPath: full path to the file to write.
    // sourceFileName: shown in the header comment.
    void writeEnumFile(const std::vector<BlorbAsset>& assets,
                       const std::string& outputBglPath,
                       const std::string& sourceFileName);

    // Phase 2 — Blorb assembly
    // Assemble an IFF/IFRS blorb from the story file and assets.
    // Returns true on error.
    struct Metadata {
        std::string ifid, title, author, headline, genre, description;
        std::string language, series, firstPublished, forgiveness;
        std::string coverDescription;
        int seriesNumber = 0;
    };
    // `coverId`: the resource number of the cover image (a Pict), or 0 for none. A Z-machine
    // blorb keeps only that image: the Z-machine targets don't draw images.
    bool build(const std::string& storyFile,
               const std::string& blorbOutPath,
               const std::vector<BlorbAsset>& assets,
               const std::string& copyright,
               bool isGlulx,
               const Metadata& meta,
               int coverId = 0);

private:
    void             writeU32BE(std::ostream& out, uint32_t v);
    std::vector<char> readFile(const std::string& path);

    // Derive a camelCase enum member name from a filename stem + extension.
    // E.g. "cover-art" + "png" → "coverArtPng"
    std::string makeMemberName(const std::string& stem, const std::string& ext);
};
