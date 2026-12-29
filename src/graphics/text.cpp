#include "graphics/text.hpp"

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include <hb-ft.h>
#include <hb.h>

#include "utils/log.hpp"
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_SIZES_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace std;

namespace {

struct GlyphBitmap {
	int             left_{};
	int             top_{};
	unsigned        width_{};
	unsigned        height_{};
	vector<uint8_t> pixels_{};
	bool            is_failed_{};

	static GlyphBitmap failure() {
		GlyphBitmap glyph{};
		glyph.is_failed_ = true;
		return glyph;
	}
};

struct FaceState {
	string                  path_{};
	int                     face_index_{};
	FT_Face                 face_{};
	hb_font_t*              hb_font_{};
	unsigned                raster_size_{};
	shared_ptr<FT_FaceRec_> owner_{};           // shared by every font that uses the same file
	FT_Size                 size_{};            // this font's own size on the shared face
	float                   bitmap_scale_{1.f}; // requested size / selected strike size; 1 for scalable faces
};

struct LoadedFont {
	string       family_{};
	Text::Weight weight_{};
	unsigned     pixel_size_{};
	// 26.6 fixed point: whole-pixel sizes make the same text a different size at each zoom.
	unsigned                             raster_size_{};
	vector<FaceState>                    faces_{};
	unordered_map<uint64_t, GlyphBitmap> glyph_cache_{};
	unordered_set<uint32_t>              unsupported_codepoints_{};

	~LoadedFont() {
		for(auto& state : faces_)
			release_face(state);
	}

	static void release_face(FaceState& state) {
		if(state.hb_font_)
			hb_font_destroy(state.hb_font_);
		if(state.size_)
			FT_Done_Size(state.size_);
		state.owner_.reset();
		state = FaceState{std::move(state.path_), state.face_index_};
	}
};

int fc_weight(Text::Weight weight) {
	switch(weight) {
		case Text::Weight::Regular:
			return FC_WEIGHT_REGULAR;
		case Text::Weight::Medium:
			return FC_WEIGHT_MEDIUM;
		case Text::Weight::DemiBold:
			return FC_WEIGHT_DEMIBOLD;
		case Text::Weight::Bold:
			return FC_WEIGHT_BOLD;
	}
	return FC_WEIGHT_REGULAR;
}

// No Fontconfig object escapes a font lookup. Destroy the result set before
// the configuration because result patterns can reference its font data.
struct FontQuery {
	FcConfig*  config_{};
	FcPattern* pattern_{};
	FcFontSet* matches_{};

	FontQuery(const string& family, unsigned pixel_size, Text::Weight weight) {
		config_ = FcInitLoadConfigAndFonts();
		if(!config_) {
			Log::logger(Log::LogLevel::Error, "Failed to initialize Fontconfig");
			return;
		}

		pattern_ = FcPatternCreate();
		if(!pattern_) {
			Log::logger(Log::LogLevel::Error, "Failed to create font pattern");
			return;
		}
		if(!FcPatternAddString(pattern_, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str())) ||
			!FcPatternAddDouble(pattern_, FC_PIXEL_SIZE, pixel_size) ||
			!FcPatternAddInteger(pattern_, FC_WEIGHT, fc_weight(weight))) {
			Log::logger(Log::LogLevel::Error, "Failed to configure font pattern");
			return;
		}
		if(!FcConfigSubstitute(config_, pattern_, FcMatchPattern)) {
			Log::logger(Log::LogLevel::Error, "Failed to apply font configuration");
			return;
		}
		FcDefaultSubstitute(pattern_);

		FcResult match_result{};
		matches_ = FcFontSort(config_, pattern_, FcTrue, nullptr, &match_result);
		if(!matches_ || matches_->nfont == 0)
			Log::logger(Log::LogLevel::Error, "No font matched {}", family);
	}

	FontQuery(const FontQuery&) = delete;

	FontQuery& operator=(const FontQuery&) = delete;

	[[nodiscard]] bool has_matches() const { return matches_ && matches_->nfont > 0; }

	~FontQuery() {
		if(matches_)
			FcFontSetDestroy(matches_);
		if(pattern_)
			FcPatternDestroy(pattern_);
		if(config_)
			FcConfigDestroy(config_);
	}
};

struct Run {
	unsigned    begin_{};
	unsigned    end_{};
	unsigned    face_index_{};
	hb_script_t script_{HB_SCRIPT_UNKNOWN};
};

struct PositionedGlyph {
	unsigned face_index_{};
	unsigned glyph_id_{};
	bool     is_cacheable_{};
	unsigned cluster_end_{}; // index of the first codepoint after the glyph's cluster
	int64_t  x_26_6_{};
	int64_t  y_26_6_{};
	int64_t  pen_end_26_6_{}; // pen position after the glyph
};

struct ShapedText {
	vector<PositionedGlyph> glyphs_{};
	int64_t                 advance_26_6_{};
};

FT_Library                                      ft_library{};
unordered_map<uint64_t, unique_ptr<LoadedFont>> loaded_fonts{};
uint64_t                                        next_font_id{1};
// Set once exit() has begun: the tables above may be destroyed before a Font in a global.
bool is_exiting{};

bool is_cacheable_codepoint(uint32_t cp) {
	if(cp >= 0x20 && cp <= 0x7e)
		return true;

	switch(cp) {
		case U'，':
		case U'。':
		case U'、':
		case U'《':
		case U'》':
		case U'？':
		case U'！':
		case U'：':
		case U'；':
		case U'“':
		case U'”':
		case U'‘':
		case U'’':
		case U'（':
		case U'）':
		case U'【':
		case U'】':
		case U'—':
		case U'…':
			return true;
		default:
			return false;
	}
}

struct DecodedCodepoint {
	uint32_t value_{};
	unsigned length_{}; // in bytes
};

// Decodes the first codepoint of a non-empty text; an invalid byte gives U+FFFD.
DecodedCodepoint decode_one(string_view text) {
	const auto first{static_cast<uint8_t>(text[0])};
	// This API produces one line. Treat line breaks and tabs as spaces.
	if(first < 0x80)
		return {first == '\n' || first == '\r' || first == '\t' ? static_cast<uint32_t>(' ') : first, 1};

	const unsigned length = first >= 0xf0 && first <= 0xf4 ? 4
		: first >= 0xe0 && first <= 0xef                   ? 3
		: first >= 0xc2 && first <= 0xdf                   ? 2
														   : 0;
	constexpr DecodedCodepoint k_invalid{0xfffd, 1};
	if(length == 0 || length > text.size())
		return k_invalid;

	uint32_t cp{first & (length == 4 ? 0x07u : length == 3 ? 0x0fu : 0x1fu)};
	for(unsigned j{1}; j < length; ++j) {
		const auto byte{static_cast<uint8_t>(text[j])};
		if((byte & 0xc0) != 0x80)
			return k_invalid;
		cp = (cp << 6) | (byte & 0x3f);
	}
	const uint32_t smallest{length == 2 ? 0x80u : length == 3 ? 0x800u : 0x10000u};
	if(cp < smallest || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
		return k_invalid;
	return {cp, length};
}

vector<uint32_t> decode_utf8(string_view text) {
	vector<uint32_t> result{};
	result.reserve(text.size());
	while(!text.empty()) {
		const auto [value, length]{decode_one(text)};
		result.push_back(value);
		text.remove_prefix(length);
	}
	return result;
}

bool extends_cluster(uint32_t cp, uint32_t previous) {
	return hb_unicode_combining_class(hb_unicode_funcs_get_default(), cp) != 0 || (cp >= 0xfe00 && cp <= 0xfe0f) ||
		(cp >= 0xe0100 && cp <= 0xe01ef) || cp == 0x200d || previous == 0x200d;
}

bool is_ignorable_for_coverage(uint32_t cp) {
	return cp == 0x200d || (cp >= 0xfe00 && cp <= 0xfe0f) || (cp >= 0xe0100 && cp <= 0xe01ef);
}

unsigned choose_face(const LoadedFont& font, const vector<uint32_t>& cps, unsigned begin, unsigned end) {
	const auto cluster{ranges::subrange(cps.begin() + begin, cps.begin() + end)};
	for(unsigned i{}; i < font.faces_.size(); ++i) {
		if(ranges::all_of(cluster, [&](uint32_t cp) {
			   return is_ignorable_for_coverage(cp) || FT_Get_Char_Index(font.faces_[i].face_, cp) != 0;
		   }))
			return i;
	}
	return static_cast<unsigned>(font.faces_.size());
}

optional<FaceState> font_source(FcPattern* pattern) {
	FcChar8* path{};
	int      index{};
	if(FcPatternGetString(pattern, FC_FILE, 0, &path) != FcResultMatch || !path) {
		Log::logger(Log::LogLevel::Error, "Matched font has no file");
		return nullopt;
	}
	FcPatternGetInteger(pattern, FC_INDEX, 0, &index);
	return FaceState{reinterpret_cast<const char*>(path), index};
}

// One FT_Face per file; a font only adds an FT_Size, so the same file is never opened twice.
unordered_map<string, weak_ptr<FT_FaceRec_>> shared_faces{};

shared_ptr<FT_FaceRec_> open_face(const string& path, int index) {
	const string key{path + '#' + to_string(index)};
	if(const auto it{shared_faces.find(key)}; it != shared_faces.end())
		if(auto face{it->second.lock()})
			return face;

	FT_Face raw{};
	if(FT_New_Face(ft_library, path.c_str(), index, &raw))
		return {};
	shared_ptr<FT_FaceRec_> face{raw, [](FT_Face f) { FT_Done_Face(f); }};
	shared_faces[key] = face;
	return face;
}

struct FaceSource {
	string path_{};
	int    face_index_{};
};

// Fontconfig's answers: it rereads its whole configuration for every query, far slower than opening the file.
map<pair<string, Text::Weight>, FaceSource> primary_faces{};

// Bitmap-only faces (color emoji) reject arbitrary sizes. Select the closest strike, preferring a
// larger one, and record how much its glyphs and metrics must be scaled.
bool set_face_size(FaceState& state, unsigned raster_size) {
	FT_Face face{state.face_};
	if(FT_IS_SCALABLE(face) || !FT_HAS_FIXED_SIZES(face)) {
		state.bitmap_scale_ = 1.f;
		return !FT_Set_Char_Size(face, 0, static_cast<FT_F26Dot6>(raster_size), 72, 72);
	}

	const auto ppem = [face](int i) { return face->available_sizes[i].y_ppem; };
	const auto target{static_cast<FT_Pos>(raster_size)};
	int        best{};
	for(int i{1}; i < face->num_fixed_sizes; ++i) {
		const bool fits{ppem(i) >= target};
		const bool best_fits{ppem(best) >= target};
		if(fits != best_fits) {
			if(fits)
				best = i;
		} else if(fits ? ppem(i) < ppem(best) : ppem(i) > ppem(best)) {
			best = i;
		}
	}
	if(ppem(best) <= 0 || FT_Select_Size(face, best))
		return false;
	state.bitmap_scale_ = static_cast<float>(raster_size) / static_cast<float>(ppem(best));
	return true;
}

FaceState* get_face(LoadedFont& font, unsigned index) {
	auto& state{font.faces_[index]};
	if(!state.face_) {
		state.owner_ = open_face(state.path_, state.face_index_);
		if(!state.owner_) {
			Log::logger(Log::LogLevel::Error, R"_(Failed to load font file, path="{}")_", state.path_);
			return nullptr;
		}
		state.face_ = state.owner_.get();
		if(FT_New_Size(state.face_, &state.size_)) {
			Log::logger(Log::LogLevel::Error, R"_(Failed to create font size, path="{}")_", state.path_);
			LoadedFont::release_face(state);
			return nullptr;
		}
	}

	// The face may be shared: select this font's size before any shaping or rasterizing.
	if(state.face_->size != state.size_)
		FT_Activate_Size(state.size_);

	const bool is_new{!state.hb_font_};
	if(state.raster_size_ != font.raster_size_) {
		if(!set_face_size(state, font.raster_size_)) {
			Log::logger(Log::LogLevel::Error, R"_(Failed to set font size, path="{}")_", state.path_);
			if(is_new)
				LoadedFont::release_face(state);
			return nullptr;
		}
		state.raster_size_ = font.raster_size_;
		if(!is_new)
			hb_ft_font_changed(state.hb_font_);
	}
	if(is_new) {
		state.hb_font_ = hb_ft_font_create_referenced(state.face_);
		if(!state.hb_font_) {
			Log::logger(Log::LogLevel::Error, "Failed to initialize HarfBuzz font");
			LoadedFont::release_face(state);
			return nullptr;
		}
	}
	return &state;
}

// Opens the font's own face as face 0.
bool open_primary_face(LoadedFont& font) {
	const pair key{font.family_, font.weight_};
	if(const auto it{primary_faces.find(key)}; it != primary_faces.end()) {
		font.faces_.push_back({it->second.path_, it->second.face_index_});
		if(get_face(font, 0))
			return true;
		// The file is gone, e.g. after a font update.
		font.faces_.clear();
		primary_faces.erase(it);
	}

	const FontQuery query(font.family_, font.pixel_size_, font.weight_);
	if(!query.has_matches())
		return false;
	for(int i{}; i < query.matches_->nfont; ++i) {
		auto source{font_source(query.matches_->fonts[i])};
		if(!source)
			continue;
		font.faces_.push_back(std::move(*source));
		if(const FaceState* const face{get_face(font, 0)}) {
			primary_faces.emplace(key, FaceSource{face->path_, face->face_index_});
			return true;
		}
		font.faces_.clear();
	}
	Log::logger(Log::LogLevel::Error, "Failed to open a font for {}", font.family_);
	return false;
}

// Selects the font's current size on all of its faces.
bool activate_faces(LoadedFont& font) {
	for(unsigned index{}; index < font.faces_.size(); ++index) {
		if(!get_face(font, index))
			return false;
	}
	return true;
}

bool prepare_raster_size(LoadedFont& font, float scale) {
	if(!isfinite(scale) || scale <= 0.f) {
		Log::logger(Log::LogLevel::Error, "Invalid text scale {}", scale);
		return false;
	}
	const float size{max(64.f, round(static_cast<float>(font.pixel_size_) * scale * 64.f))};
	if(!isfinite(size) || size >= static_cast<float>(numeric_limits<int32_t>::max())) {
		Log::logger(Log::LogLevel::Error, "Text raster size is too large");
		return false;
	}
	const auto raster_size{static_cast<unsigned>(size)};
	if(font.raster_size_ != raster_size) {
		// Cached glyphs contain pixels for the previous raster size.
		font.glyph_cache_.clear();
		font.raster_size_ = raster_size;
	}
	return activate_faces(font);
}

bool pattern_covers(FcPattern* pattern, const vector<uint32_t>& cps, unsigned begin, unsigned end) {
	FcCharSet* charset{};
	if(FcPatternGetCharSet(pattern, FC_CHARSET, 0, &charset) != FcResultMatch)
		return false;
	const auto cluster{ranges::subrange(cps.begin() + begin, cps.begin() + end)};
	return ranges::all_of(cluster, [&](uint32_t cp) {
		return is_ignorable_for_coverage(cp) || FcCharSetHasChar(charset, cp);
	});
}

void resolve_missing_faces(LoadedFont& font, const vector<uint32_t>& cps) {
	struct MissingCluster {
		unsigned begin_{};
		unsigned end_{};
	};

	vector<MissingCluster> missing{};

	for(unsigned begin{}; begin < cps.size();) {
		unsigned end{begin + 1};
		while(end < cps.size() && extends_cluster(cps[end], cps[end - 1]))
			++end;

		if(choose_face(font, cps, begin, end) == font.faces_.size()) {
			const auto cluster{ranges::subrange(cps.begin() + begin, cps.begin() + end)};
			const bool is_already_unsupported{ranges::any_of(cluster,
				[&](uint32_t cp) { return font.unsupported_codepoints_.contains(cp); })};
			if(!is_already_unsupported)
				missing.push_back({begin, end});
		}
		begin = end;
	}
	if(missing.empty())
		return;

	// One short-lived Fontconfig lookup handles every missing cluster in this
	// line. Only copied paths and face indices remain after this function.
	const FontQuery query(font.family_, font.pixel_size_, font.weight_);
	if(!query.matches_)
		return;
	for(const auto& cluster : missing) {
		if(choose_face(font, cps, cluster.begin_, cluster.end_) != font.faces_.size())
			continue;

		bool is_resolved{};
		bool has_failed_candidate{};
		for(int i{}; i < query.matches_->nfont; ++i) {
			FcPattern* pattern{query.matches_->fonts[i]};
			if(!pattern_covers(pattern, cps, cluster.begin_, cluster.end_))
				continue;

			auto source{font_source(pattern)};
			if(!source) {
				has_failed_candidate = true;
				continue;
			}
			const bool is_loaded{ranges::any_of(font.faces_, [&](const FaceState& face) {
				return face.path_ == source->path_ && face.face_index_ == source->face_index_;
			})};
			if(is_loaded)
				continue;

			font.faces_.push_back(std::move(*source));
			const unsigned index{static_cast<unsigned>(font.faces_.size() - 1)};
			if(!get_face(font, index)) {
				font.faces_.pop_back();
				has_failed_candidate = true;
				continue;
			}
			if(choose_face(font, cps, cluster.begin_, cluster.end_) == index) {
				is_resolved = true;
				break;
			}
		}

		if(!is_resolved && !has_failed_candidate) {
			for(unsigned i{cluster.begin_}; i < cluster.end_; ++i)
				if(!is_ignorable_for_coverage(cps[i]))
					font.unsupported_codepoints_.insert(cps[i]);
		}
	}
}

vector<Run> make_runs(const LoadedFont& font, const vector<uint32_t>& cps) {
	vector<Run> runs{};
	for(unsigned begin{}; begin < cps.size();) {
		unsigned end{begin + 1};
		while(end < cps.size() && extends_cluster(cps[end], cps[end - 1]))
			++end;

		unsigned face_index{choose_face(font, cps, begin, end)};
		if(face_index == font.faces_.size())
			face_index = 0; // .notdef glyph
		hb_script_t script{HB_SCRIPT_COMMON};
		for(unsigned j{begin}; j < end; ++j) {
			const auto candidate{hb_unicode_script(hb_unicode_funcs_get_default(), cps[j])};
			if(candidate != HB_SCRIPT_COMMON && candidate != HB_SCRIPT_INHERITED) {
				script = candidate;
				break;
			}
		}
		if(script == HB_SCRIPT_COMMON && !runs.empty())
			script = runs.back().script_;

		if(!runs.empty() && runs.back().face_index_ == face_index &&
			(runs.back().script_ == script || script == HB_SCRIPT_COMMON)) {
			runs.back().end_ = end;
		} else {
			runs.push_back({begin, end, face_index, script});
		}
		begin = end;
	}
	return runs;
}

struct PixelPhase {
	int64_t  whole_{};
	unsigned phase_{};
};

PixelPhase split_26_6(int64_t v) {
	const int64_t quarters{(v + 8) >> 4};
	return {quarters >> 2, static_cast<unsigned>(quarters & 3)};
}

uint64_t glyph_key(unsigned face_index, unsigned glyph_id, unsigned phase_x, unsigned phase_y) {
	return (static_cast<uint64_t>(face_index) << 36) | (static_cast<uint64_t>(phase_x) << 34) |
		(static_cast<uint64_t>(phase_y) << 32) | glyph_id;
}

struct Tap {
	unsigned source_{};
	float    weight_{};
};

// Target pixel i spans source coordinates [start + i / scale, start + (i + 1) / scale). Each tap
// weighs one overlapped source pixel by the fraction of the target pixel it covers.
vector<vector<Tap>> box_taps(unsigned target_count, unsigned source_count, double start, double scale) {
	vector<vector<Tap>> taps(target_count);
	for(unsigned i{}; i < target_count; ++i) {
		const double begin{start + i / scale};
		const double end{begin + 1. / scale};
		const auto   first{static_cast<unsigned>(max(0., floor(begin)))};
		const auto   last{static_cast<unsigned>(clamp(ceil(end), 0., static_cast<double>(source_count)))};
		for(unsigned s{first}; s < last; ++s) {
			const double overlap{min(end, s + 1.) - max(begin, static_cast<double>(s))};
			if(overlap > 0.)
				taps[i].push_back({s, static_cast<float>(overlap * scale)});
		}
	}
	return taps;
}

// Fixed strikes are far larger than UI text; box-filter them to the requested size, placed at
// the same quarter-pixel phase outlines are rendered at.
GlyphBitmap scale_strike(const GlyphBitmap& source, float scale, unsigned phase_x, unsigned phase_y) {
	const double left{source.left_ * double{scale} + phase_x * .25};
	const double top{source.top_ * double{scale} - phase_y * .25};
	GlyphBitmap  result{};
	result.left_   = static_cast<int>(floor(left));
	result.top_    = static_cast<int>(ceil(top));
	result.width_  = static_cast<unsigned>(ceil(left + source.width_ * double{scale}) - result.left_);
	result.height_ = static_cast<unsigned>(result.top_ - floor(top - source.height_ * double{scale}));

	const auto columns{box_taps(result.width_, source.width_, (result.left_ - left) / scale, scale)};
	const auto rows{box_taps(result.height_, source.height_, (top - result.top_) / scale, scale)};

	PageVector<float> horizontal(static_cast<size_t>(source.height_) * result.width_);
	for(unsigned y{}; y < source.height_; ++y) {
		const auto* row{source.pixels_.data() + static_cast<size_t>(y) * source.width_};
		for(unsigned x{}; x < result.width_; ++x) {
			float sum{};
			for(const auto& tap : columns[x])
				sum += row[tap.source_] * tap.weight_;
			horizontal[static_cast<size_t>(y) * result.width_ + x] = sum;
		}
	}

	result.pixels_.resize(static_cast<size_t>(result.width_) * result.height_);
	for(unsigned y{}; y < result.height_; ++y) {
		for(unsigned x{}; x < result.width_; ++x) {
			float sum{};
			for(const auto& tap : rows[y])
				sum += horizontal[static_cast<size_t>(tap.source_) * result.width_ + x] * tap.weight_;
			result.pixels_[static_cast<size_t>(y) * result.width_ + x] =
				static_cast<uint8_t>(clamp(lround(sum), 0l, 255l));
		}
	}
	return result;
}

GlyphBitmap rasterize(LoadedFont& font, unsigned face_index, unsigned glyph_id, unsigned phase_x, unsigned phase_y) {
	const FaceState& state{font.faces_[face_index]};
	FT_Face          face{state.face_};
	// Not full hinting: it reshapes glyphs per phase and size, so moving text would shimmer.
	if(FT_Load_Glyph(face, glyph_id, FT_LOAD_COLOR | FT_LOAD_TARGET_LIGHT)) {
		Log::logger(Log::LogLevel::Error, "Failed to load glyph {}", glyph_id);
		return GlyphBitmap::failure();
	}
	if(face->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
		FT_Outline_Translate(&face->glyph->outline,
			static_cast<FT_Pos>(phase_x) * 16,
			-static_cast<FT_Pos>(phase_y) * 16);
		if(FT_Render_Glyph(face->glyph, FT_RENDER_MODE_LIGHT)) {
			Log::logger(Log::LogLevel::Error, "Failed to rasterize glyph {}", glyph_id);
			return GlyphBitmap::failure();
		}
	}

	const FT_Bitmap& bitmap{face->glyph->bitmap};
	GlyphBitmap      result{};
	result.left_   = face->glyph->bitmap_left;
	result.top_    = face->glyph->bitmap_top;
	result.width_  = bitmap.width;
	result.height_ = bitmap.rows;
	if(result.height_ && result.width_ > numeric_limits<size_t>::max() / result.height_) {
		Log::logger(Log::LogLevel::Error, "Glyph bitmap dimensions are too large");
		return GlyphBitmap::failure();
	}
	result.pixels_.resize(static_cast<size_t>(result.width_) * result.height_);

	if(!result.width_ || !result.height_)
		return result;
	if(!bitmap.buffer) {
		Log::logger(Log::LogLevel::Error, "Glyph bitmap has no pixels");
		return GlyphBitmap::failure();
	}

	const auto pitch{static_cast<size_t>(abs(bitmap.pitch))};
	for(unsigned y{}; y < result.height_; ++y) {
		const unsigned source_y{bitmap.pitch < 0 ? result.height_ - 1 - y : y};
		const auto*    row{bitmap.buffer + static_cast<size_t>(source_y) * pitch};
		for(unsigned x{}; x < result.width_; ++x) {
			uint8_t alpha{};
			switch(bitmap.pixel_mode) {
				case FT_PIXEL_MODE_GRAY:
					alpha = bitmap.num_grays == 256 ? row[x]
						: bitmap.num_grays > 1      ? static_cast<uint8_t>(row[x] * 255u / (bitmap.num_grays - 1))
													: 0;
					break;
				case FT_PIXEL_MODE_MONO:
					alpha = (row[x / 8] & (0x80u >> (x % 8))) ? 255 : 0;
					break;
				case FT_PIXEL_MODE_BGRA:
					alpha = row[x * 4 + 3];
					break;
				default:
					Log::logger(Log::LogLevel::Error, "Unsupported glyph pixel mode {}", bitmap.pixel_mode);
					return GlyphBitmap::failure();
			}
			result.pixels_[static_cast<size_t>(y) * result.width_ + x] = alpha;
		}
	}
	if(state.bitmap_scale_ != 1.f)
		return scale_strike(result, state.bitmap_scale_, phase_x, phase_y);
	return result;
}

const GlyphBitmap& get_glyph(LoadedFont&  font,
	const PositionedGlyph&                placement,
	unsigned                              phase_x,
	unsigned                              phase_y,
	unordered_map<uint64_t, GlyphBitmap>& scratch) {
	const auto key{glyph_key(placement.face_index_, placement.glyph_id_, phase_x, phase_y)};
	if(placement.is_cacheable_) {
		const auto cached{font.glyph_cache_.find(key)};
		if(cached != font.glyph_cache_.end())
			return cached->second;
	}

	auto it{scratch.find(key)};
	if(it == scratch.end()) {
		auto glyph{rasterize(font, placement.face_index_, placement.glyph_id_, phase_x, phase_y)};
		if(placement.is_cacheable_ && !glyph.is_failed_)
			return font.glyph_cache_.emplace(key, std::move(glyph)).first->second;
		it = scratch.emplace(key, std::move(glyph)).first;
	}
	return it->second;
}

// Positions the glyphs of text at the size its faces are set to; nullopt, after logging why, on failure.
optional<ShapedText> shape(LoadedFont& font, const vector<uint32_t>& cps) {
	if(cps.size() > static_cast<size_t>(numeric_limits<int>::max())) {
		Log::logger(Log::LogLevel::Error, "Text is too long to shape");
		return nullopt;
	}
	resolve_missing_faces(font, cps);

	ShapedText result{};
	result.glyphs_.reserve(cps.size());
	int64_t pen_x{};
	int64_t pen_y{};
	for(const auto& run : make_runs(font, cps)) {
		hb_buffer_t* const buffer{hb_buffer_create()};
		if(!buffer) {
			Log::logger(Log::LogLevel::Error, "Failed to create HarfBuzz buffer");
			return nullopt;
		}
		hb_buffer_add_codepoints(buffer,
			cps.data(),
			static_cast<int>(cps.size()),
			run.begin_,
			static_cast<int>(run.end_ - run.begin_));
		hb_buffer_set_direction(buffer, HB_DIRECTION_LTR);
		if(run.script_ != HB_SCRIPT_UNKNOWN && run.script_ != HB_SCRIPT_COMMON)
			hb_buffer_set_script(buffer, run.script_);
		hb_buffer_guess_segment_properties(buffer);
		hb_shape(font.faces_[run.face_index_].hb_font_, buffer, nullptr, 0);

		// HarfBuzz measures a strike face at the strike's size, not the requested one.
		const double bitmap_scale{font.faces_[run.face_index_].bitmap_scale_};
		const auto   scaled = [bitmap_scale](hb_position_t v) {
			return bitmap_scale == 1. ? int64_t{v} : static_cast<int64_t>(llround(v * bitmap_scale));
		};

		unsigned    count{};
		const auto* infos{hb_buffer_get_glyph_infos(buffer, &count)};
		const auto* positions{hb_buffer_get_glyph_positions(buffer, &count)};
		// In left-to-right text the cluster values never decrease, so a cluster ends where the next one begins.
		for(unsigned i{}; i < count;) {
			const unsigned cluster{infos[i].cluster};
			unsigned       next{i + 1};
			while(next < count && infos[next].cluster == cluster)
				++next;
			const unsigned cluster_end{next < count ? infos[next].cluster : run.end_};
			const bool     is_cacheable{
				ranges::all_of(cps.begin() + cluster, cps.begin() + cluster_end, is_cacheable_codepoint)};
			for(; i < next; ++i) {
				const int64_t x{pen_x + scaled(positions[i].x_offset)};
				const int64_t y{pen_y + scaled(positions[i].y_offset)};
				pen_x += scaled(positions[i].x_advance);
				pen_y += scaled(positions[i].y_advance);
				result.glyphs_.push_back({
					.face_index_   = run.face_index_,
					.glyph_id_     = infos[i].codepoint,
					.is_cacheable_ = is_cacheable,
					.cluster_end_  = cluster_end,
					.x_26_6_       = x,
					.y_26_6_       = y,
					.pen_end_26_6_ = pen_x,
				});
			}
		}
		hb_buffer_destroy(buffer);
	}
	result.advance_26_6_ = pen_x;
	return result;
}

LoadedFont* require_font(FontHandle handle) {
	const auto it{loaded_fonts.find(handle.id_)};
	if(it == loaded_fonts.end()) {
		Log::logger(Log::LogLevel::Error, "Invalid text font handle {}", handle.id_);
		return nullptr;
	}
	return it->second.get();
}

// Advances grow linearly with the size, so text is measured at whatever size the font is set to: changing it
// would drop the cached glyphs.
float to_logical(const LoadedFont& font, int64_t v_26_6) {
	return static_cast<float>(v_26_6) * static_cast<float>(font.pixel_size_) / static_cast<float>(font.raster_size_);
}

}

namespace Text {
void init() {
	if(ft_library) {
		Log::logger(Log::LogLevel::Warning, "Text is already initialized");
		return;
	}
	FT_Library library{};
	if(FT_Init_FreeType(&library))
		Log::fatal("Failed to initialize FreeType");
	ft_library = library;
	atexit([] { is_exiting = true; });
}

FontHandle load_font(string_view family, unsigned pixel_size, Text::Weight weight) {
	if(!ft_library) {
		Log::logger(Log::LogLevel::Error, "Text is not initialized");
		return {};
	}
	if(family.empty() || !pixel_size) {
		Log::logger(Log::LogLevel::Error, "Font family and pixel size are required");
		return {};
	}

	auto font{make_unique<LoadedFont>()};
	font->family_      = family;
	font->weight_      = weight;
	font->pixel_size_  = pixel_size;
	font->raster_size_ = pixel_size * 64;
	if(!open_primary_face(*font))
		return {};

	if(!next_font_id) {
		Log::logger(Log::LogLevel::Error, "Text font handle limit reached");
		return {};
	}
	FontHandle handle{next_font_id++};
	loaded_fonts.emplace(handle.id_, std::move(font));
	return handle;
}

void unload_font(FontHandle font) {
	if(is_exiting)
		return;
	if(loaded_fonts.erase(font.id_) != 1)
		Log::logger(Log::LogLevel::Warning, "Invalid text font handle {}", font.id_);
	erase_if(shared_faces, [](const auto& entry) { return entry.second.expired(); });
}

unsigned raster_size(FontHandle handle, float scale) {
	const auto it{loaded_fonts.find(handle.id_)};
	if(it == loaded_fonts.end() || !isfinite(scale) || scale <= 0.f)
		return 0;
	const float size{max(64.f, round(static_cast<float>(it->second->pixel_size_) * scale * 64.f))};
	return size < static_cast<float>(numeric_limits<int32_t>::max()) ? static_cast<unsigned>(size) : 0;
}

Metrics get_metrics(FontHandle handle) {
	LoadedFont* const font{require_font(handle)};
	if(!font || font->faces_.empty() || !get_face(*font, 0))
		return {};
	// Design units keep the line the same at every raster scale, unlike the hinted size metrics.
	const FT_Face face{font->faces_[0].face_};
	const float   px{static_cast<float>(font->pixel_size_)};
	if(!FT_IS_SCALABLE(face) || face->units_per_EM == 0)
		return {.ascender_ = px * .8f, .descender_ = px * .2f};
	const float k{px / static_cast<float>(face->units_per_EM)};
	return {
		.ascender_  = static_cast<float>(face->ascender) * k,
		.descender_ = -static_cast<float>(face->descender) * k,
	};
}

Text::Bitmap draw(string_view text, FontHandle handle, float scale, float sub_x, float sub_y) {
	LoadedFont* const font{require_font(handle)};
	Bitmap            bitmap{};
	if(!font || text.empty())
		return bitmap;
	if(!prepare_raster_size(*font, scale))
		return bitmap;

	const auto shaped{shape(*font, decode_utf8(text))};
	if(!shaped)
		return bitmap;

	bitmap.advance_x_ = static_cast<float>(shaped->advance_26_6_) / 64.f;
	unordered_map<uint64_t, GlyphBitmap> scratch{};
	int64_t                              min_x{min<int64_t>(0, static_cast<int64_t>(floor(bitmap.advance_x_)))};
	int64_t                              max_x{max<int64_t>(0, static_cast<int64_t>(ceil(bitmap.advance_x_)))};
	int64_t                              min_y{};
	int64_t                              max_y{};
	bool                                 has_pixels{};

	const int64_t sub_x_26_6{lround(clamp(sub_x, 0.f, 1.f) * 64.f)};
	const int64_t sub_y_26_6{lround(clamp(sub_y, 0.f, 1.f) * 64.f)};
	const auto    pen = [&](const PositionedGlyph& placement) {
		return pair{split_26_6(placement.x_26_6_ + sub_x_26_6), split_26_6(sub_y_26_6 - placement.y_26_6_)};
	};

	struct InkedGlyph {
		const GlyphBitmap* bitmap_{}; // in one of the two maps, whose elements never move
		int64_t            x_{};
		int64_t            y_{};
	};

	vector<InkedGlyph> inked{};
	inked.reserve(shaped->glyphs_.size());
	for(const auto& placement : shaped->glyphs_) {
		const auto [px, py] = pen(placement);
		const auto& glyph{get_glyph(*font, placement, px.phase_, py.phase_, scratch)};
		if(glyph.pixels_.empty())
			continue;
		const auto x{px.whole_ + glyph.left_};
		const auto y{py.whole_ - glyph.top_};
		inked.push_back({&glyph, x, y});
		min_x = min(min_x, x);
		max_x = max(max_x, x + glyph.width_);
		if(!has_pixels) {
			min_y      = y;
			max_y      = y + glyph.height_;
			has_pixels = true;
		} else {
			min_y = min(min_y, y);
			max_y = max(max_y, y + glyph.height_);
		}
	}

	if(max_x - min_x > numeric_limits<uint32_t>::max() || max_y - min_y > numeric_limits<uint32_t>::max() ||
		min_x < numeric_limits<int32_t>::min() || min_y < numeric_limits<int32_t>::min()) {
		Log::logger(Log::LogLevel::Error, "Text bitmap dimensions are too large");
		return {};
	}

	bitmap.width_    = static_cast<uint32_t>(max_x - min_x);
	bitmap.height_   = static_cast<uint32_t>(max_y - min_y);
	bitmap.stride_   = bitmap.width_;
	bitmap.offset_x_ = static_cast<int32_t>(min_x);
	bitmap.offset_y_ = static_cast<int32_t>(min_y);
	if(bitmap.height_ && bitmap.width_ > numeric_limits<size_t>::max() / bitmap.height_) {
		Log::logger(Log::LogLevel::Error, "Text bitmap dimensions are too large");
		return {};
	}
	bitmap.pixels_.resize(static_cast<size_t>(bitmap.width_) * bitmap.height_);

	for(const auto& [glyph_bitmap, glyph_x, glyph_y] : inked) {
		const auto& glyph{*glyph_bitmap};
		const auto  x{glyph_x - min_x};
		const auto  y{glyph_y - min_y};
		for(unsigned row{}; row < glyph.height_; ++row) {
			for(unsigned col{}; col < glyph.width_; ++col) {
				const auto source{glyph.pixels_[static_cast<size_t>(row) * glyph.width_ + col]};
				auto&      target{
					bitmap.pixels_[static_cast<size_t>(y + row) * bitmap.stride_ + static_cast<size_t>(x) + col]};
				target = static_cast<uint8_t>(source + (static_cast<unsigned>(target) * (255u - source) + 127u) / 255u);
			}
		}
	}
	return bitmap;
}

float measure(string_view text, FontHandle handle) {
	LoadedFont* const font{require_font(handle)};
	if(!font || text.empty() || !activate_faces(*font))
		return 0.f;
	const auto shaped{shape(*font, decode_utf8(text))};
	return shaped ? to_logical(*font, shaped->advance_26_6_) : 0.f;
}

size_t fit(string_view text, FontHandle handle, float max_width, string_view suffix) {
	LoadedFont* const font{require_font(handle)};
	if(!font || text.empty() || !activate_faces(*font))
		return text.size();
	const auto shaped{shape(*font, decode_utf8(text))};
	if(!shaped || to_logical(*font, shaped->advance_26_6_) <= max_width)
		return text.size();

	const float room{max_width - measure(suffix, handle)};
	const auto& glyphs{shaped->glyphs_};
	size_t      count{};
	while(count < glyphs.size() && to_logical(*font, glyphs[count].pen_end_26_6_) <= room)
		++count;
	// Drop the last cluster if only some of its glyphs fit.
	while(count > 0 && count < glyphs.size() && glyphs[count - 1].cluster_end_ == glyphs[count].cluster_end_)
		--count;

	while(count > 0) {
		const unsigned end{glyphs[count - 1].cluster_end_};
		size_t         bytes{};
		for(unsigned i{}; i < end; ++i)
			bytes += decode_one(text.substr(bytes)).length_;
		// Kerning is different next to the suffix, which can make the line a little wider than its parts.
		if(measure(string{text.substr(0, bytes)}.append(suffix), handle) <= max_width)
			return bytes;
		while(count > 0 && glyphs[count - 1].cluster_end_ == end)
			--count;
	}
	return 0;
}

void shutdown() {
	loaded_fonts.clear();
	shared_faces.clear();
	primary_faces.clear();
	if(ft_library) {
		FT_Done_FreeType(ft_library);
		ft_library = nullptr;
	}
}

}
