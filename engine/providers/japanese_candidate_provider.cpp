#include "japanese_candidate_provider.h"
#include "../japanese/japanese_matrix_search.h"
#include "../japanese/japanese_completion.h"
#include "../japanese/romaji_converter.h"
#include "../schemes/japanese_romaji_scheme.h"
#include "../user_dictionary/user_dictionary_journal.h"
#include "../quanpin/quanpin_query.h"
#include <algorithm>
#include <cctype>
#include <mutex>
#include <iterator>
#include <unordered_map>
#include "../core/data_path.h"
#include "../contracts/assets/assets.h"
#include <unordered_set>
#include <utility>

namespace
{
constexpr int kNoMutation = 0;

struct EndingCost
{
    std::uint16_t state;
    std::int16_t cost;
};
#include "../japanese/japanese_ending_costs.inc"

int EndingBias(const japanese::SentenceCandidate &literal)
{
    const auto state = literal.final_pos_group + (literal.single_lemma ? 256 : 0);
    const auto entry = std::lower_bound(std::begin(kEndingCostsByState), std::end(kEndingCostsByState), state,
                                        [](const auto &row, int value) { return row.state < value; });
    if (entry != std::end(kEndingCostsByState) && entry->state == state)
        return entry->cost;
    return literal.single_lemma ? kLexicalEndingCost : kSegmentedEndingCost;
}

using SharedDecoder = std::shared_ptr<const japanese::JapaneseSentenceDecoder>;

SharedDecoder SharedSentenceDecoder(const std::string &path)
{
    static std::mutex mutex;
    static std::unordered_map<std::string, std::weak_ptr<const japanese::JapaneseSentenceDecoder>> models;
    std::lock_guard lock(mutex);
    for (auto it = models.begin(); it != models.end();)
        it = it->second.expired() ? models.erase(it) : std::next(it);
    auto &entry = models[path];
    if (auto existing = entry.lock())
        return existing;
    auto model = std::make_shared<const japanese::JapaneseSentenceDecoder>(path);
    if (model->ready())
        entry = model;
    return model;
}

// WordItem 默认带 Quanpin。日文候选必须标上自己的方案，否则调频、置顶、造词会把罗马音当拼音键，
// 把日文词写进拼音词库的日志，升级回放时它们就成了中文候选（#869）。
WordItem JapaneseItem(const std::string &code, const std::string &value, std::int64_t weight, CandidateSource source)
{
    WordItem item(code, value, weight, source);
    item.scheme = SchemeType::JapaneseRomaji;
    return item;
}

void AppendUnique(std::vector<WordItem> &items, std::unordered_set<std::string> &seen, const std::string &code,
                  const std::string &value, std::int64_t weight, CandidateSource source = CandidateSource::Database,
                  std::string_view completion_reading = {})
{
    if (!value.empty() && seen.insert(value).second)
    {
        auto item = JapaneseItem(code, value, weight, source);
        item.canonical_pinyin = completion_reading;
        items.push_back(std::move(item));
    }
}

std::string EscapeLikePrefix(const std::string &code)
{
    std::string escaped;
    escaped.reserve(code.size() + 1);
    for (const char ch : code)
    {
        if (ch == '%' || ch == '_' || ch == '#')
            escaped.push_back('#');
        escaped.push_back(ch);
    }
    escaped.push_back('%');
    return escaped;
}
void BindLegacyReading(sqlite3_stmt *statement, const std::string &typed, const std::string &reading)
{
    sqlite3_reset(statement);
    sqlite3_bind_text(statement, 1, typed.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(statement, 2, reading.c_str(), -1, SQLITE_TRANSIENT);
    const auto ordinary = EscapeLikePrefix(reading);
    const auto prefixed = EscapeLikePrefix("q" + reading);
    sqlite3_bind_text(statement, 3, ordinary.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(statement, 4, prefixed.c_str(), -1, SQLITE_TRANSIENT);
}
// For a long-vowel reading, a shared katakana prefix followed by competing
// transcriptions is evidence for trying the corpus loanword model. A stable
// mixed-script clause retains its conversion.
bool CompetingLoanwordTails(const std::string &katakana, const std::vector<japanese::SentenceCandidate> &paths)
{
    if (paths.size() < 2)
        return false;
    const auto &first = paths.front();
    size_t prefix = 0;
    while (prefix + 3 <= katakana.size() && first.text.compare(prefix, 3, katakana, prefix, 3) == 0)
        prefix += 3;
    if (prefix < 6 || prefix == katakana.size())
        return false;
    return std::any_of(paths.begin() + 1, paths.end(), [&](const auto &path) {
        return path.reading_length == first.reading_length && path.cost <= first.cost + 1800 &&
               path.text.size() > prefix && path.text.compare(0, prefix, first.text, 0, prefix) == 0 &&
               path.text.compare(prefix, 3, first.text, prefix, 3) != 0;
    });
}
// Learned positions belong to their own reading, but a deliberate choice can
// take priority over guesses covering more input. Keep the available prefix
// slots for the rest of the list even when a journal contains an unrelated word.
void RankPersonalCandidates(std::vector<WordItem> &items, size_t full_length, bool weak_full_reading)
{
    const auto learned = [](const WordItem &item) {
        return item.source == CandidateSource::UserDatabase && !item.prefix_completion &&
               item.weight > user_dictionary::JapaneseUnlearnedWeight;
    };
    const auto end_preferred = std::stable_partition(items.begin(), items.end(), [&](const WordItem &item) {
        return learned(item) && (weak_full_reading || item.pinyin.size() == full_length ||
                                 item.weight >= user_dictionary::JapaneseDefaultWeight);
    });
    std::stable_sort(items.begin(), end_preferred, [](const WordItem &a, const WordItem &b) {
        return a.weight == b.weight ? a.pinyin.size() > b.pinyin.size() : a.weight > b.weight;
    });
    // An ordinary learned prefix gets an early slot. Keep a well-supported
    // complete conversion above it when both are available.
    auto first_short_slot = end_preferred;
    if (first_short_slot == items.begin() && first_short_slot != items.end())
        ++first_short_slot;
    const auto best_short = std::max_element(first_short_slot, items.end(), [&](const auto &a, const auto &b) {
        const auto priority = [&](const auto &item) {
            return learned(item) && item.pinyin.size() < full_length ? item.weight : std::int64_t{0};
        };
        return priority(a) < priority(b);
    });
    if (best_short != items.end() && learned(*best_short) && best_short->pinyin.size() < full_length)
        std::rotate(first_short_slot, best_short, std::next(best_short));
    struct ReadingGroup
    {
        std::vector<WordItem> items;
        size_t next = 0;
    };
    std::unordered_map<size_t, ReadingGroup> groups;
    std::vector<size_t> slots;
    slots.reserve(items.end() - end_preferred);
    for (auto it = end_preferred; it != items.end(); ++it)
    {
        const auto length = it->pinyin.size();
        slots.push_back(length);
        groups[length].items.push_back(std::move(*it));
    }
    const auto weight = [](const WordItem &item) {
        // Keep a typed conversion above untyped completions, then use the
        // stored weights to order personal completions within that cap.
        const auto capped = item.source == CandidateSource::UserDatabase && item.prefix_completion
                                ? (std::min)(item.weight, std::int64_t{user_dictionary::JapaneseUnlearnedWeight - 1})
                                : item.weight;
        return std::pair{capped, item.weight};
    };
    for (auto &entry : groups)
    {
        auto &group = entry.second.items;
        std::stable_sort(group.begin(), group.end(),
                         [&](const auto &a, const auto &b) { return weight(a) > weight(b); });
    }
    auto slot = end_preferred;
    for (const auto length : slots)
    {
        auto &group = groups.at(length);
        *slot++ = std::move(group.items[group.next++]);
    }
}
} // namespace

JapaneseCandidateProvider::JapaneseCandidateProvider(std::string db_path, std::string model_path,
                                                     std::string journal_path)
    : db_path_(db_path.empty() ? quanpin::get_default_db_path() : std::move(db_path)),
      model_path_(model_path.empty()
                      ? metasequoia::path_to_utf8(metasequoia::data_file_path(metasequoia::assets::japanese_model))
                      : std::move(model_path)),
      journal_path_(std::move(journal_path))
{
}

JapaneseCandidateProvider::~JapaneseCandidateProvider()
{
    close_database();
}

std::vector<WordItem> JapaneseCandidateProvider::query(const QueryRequest &request)
{
    if (!request.valid || request.scheme != SchemeType::JapaneseRomaji)
    {
        return {};
    }

    const auto segment = japanese::FirstRomajiSegment(request.raw_input);
    if (segment.empty())
        return {};
    const size_t start = static_cast<size_t>(segment.data() - request.raw_input.data());
    QueryRequest active = request;
    active.raw_input = std::string(segment);
    active.raw_input_with_cases = request.raw_input_with_cases.substr(start, segment.size());
    auto items = query_segment(active, start + segment.size() < request.raw_input.size());
    if (!journal_path_.empty())
    {
        const bool weak_full_reading = items.empty() || items.front().pinyin.size() < segment.size();
        const auto converted = japanese::ConvertRomaji(segment);
        const std::string key = converted.hiragana + converted.pending;
        std::unordered_map<size_t, std::string> by_input;
        std::unordered_map<std::string, size_t> by_reading;
        for (const auto &boundary : converted.segments)
        {
            auto reading = converted.hiragana.substr(0, boundary.hiragana_end);
            by_input.emplace(boundary.input_end, reading);
            by_reading.emplace(std::move(reading), boundary.input_end);
        }
        by_input[segment.size()] = key;
        by_reading[key] = segment.size();
        std::unordered_map<size_t, int> ranks;
        for (auto &item : items)
        {
            const size_t length = item.pinyin.size();
            const auto &typed_reading = by_input[length];
            if (item.canonical_pinyin.empty())
                item.canonical_pinyin = typed_reading;
            item.prefix_completion = item.canonical_pinyin != typed_reading;
            item.weight = (std::max)(1, user_dictionary::JapaneseUnlearnedWeight - 16 * ranks[length]++);
        }
        std::string completion_stem;
        std::vector<std::string> next_kana;
        if (start + segment.size() == request.raw_input.size() && converted.hiragana.size() >= 3)
        {
            completion_stem = converted.hiragana;
            if (converted.ambiguous_nasal)
            {
                completion_stem.resize(completion_stem.size() - 3);
                next_kana = japanese::KanaForRomajiPrefix("n");
                next_kana.emplace_back("ん");
            }
            else if (!converted.pending.empty())
            {
                next_kana = japanese::KanaForRomajiPrefix(converted.pending);
                if (next_kana.empty())
                    completion_stem.clear();
            }
            else if (completion_stem.size() < 6)
                completion_stem.clear();
        }
        const auto entries = user_dictionary::japanese_entries(journal_path_, key, completion_stem, next_kana, items);
        for (const auto &entry : entries)
        {
            const auto it = by_reading.find(entry.reading);
            if (it == by_reading.end() && !entry.completion)
                continue;
            const auto consumed = entry.completion ? segment.size() : it->second;
            const auto match =
                std::find_if(items.begin(), items.end(), [&](const auto &item) { return item.word == entry.word; });
            if (entry.deleted)
            {
                if (match != items.end() && match->pinyin.size() == consumed &&
                    (!entry.completion || match->canonical_pinyin == entry.reading))
                    items.erase(match);
                continue;
            }
            if (match != items.end() &&
                ((match->source == CandidateSource::UserDatabase &&
                  (match->weight > entry.weight || (entry.completion && !match->prefix_completion))) ||
                 (match->pinyin.size() > consumed && entry.weight <= user_dictionary::JapaneseUnlearnedWeight)))
                continue;
            auto personal = JapaneseItem(active.raw_input_with_cases.substr(0, consumed), entry.word, entry.weight,
                                         CandidateSource::UserDatabase);
            personal.canonical_pinyin = entry.reading;
            personal.prefix_completion = entry.completion;
            if (match == items.end())
                items.push_back(std::move(personal));
            else
                *match = std::move(personal);
        }
        if (!entries.empty())
            RankPersonalCandidates(items, segment.size(), weak_full_reading);
    }
    for (auto &item : items)
        item.pinyin.insert(0, request.raw_input_with_cases, 0, start);
    return items;
}

std::vector<WordItem> JapaneseCandidateProvider::query_segment(const QueryRequest &request, bool closed)
{
    std::vector<WordItem> candidates;
    std::unordered_set<std::string> seen;

    // 单独按 '-' 时给出两个候选：长音符 ー 在前，普通连字符 '-' 在后。
    // 这里直接返回，避免句子搜索在两项之间插进无关候选。
    if (request.raw_input == "-")
    {
        AppendUnique(candidates, seen, request.raw_input_with_cases, "ー", 1000000, CandidateSource::Generated);
        AppendUnique(candidates, seen, request.raw_input_with_cases, "-", 999999, CandidateSource::Generated);
        return candidates;
    }

    const auto conversion = japanese::ConvertRomaji(request.raw_input);
    const bool kana_first = japanese::IsSingleKanaConversion(conversion);

    if (kana_first)
    {
        AppendUnique(candidates, seen, request.raw_input_with_cases, conversion.hiragana, 1000000,
                     CandidateSource::Generated);
        AppendUnique(candidates, seen, request.raw_input_with_cases, japanese::HiraganaToKatakana(conversion.hiragana),
                     999999, CandidateSource::Generated);
    }

    std::string completion_base;
    std::unordered_map<size_t, japanese::SentenceCandidate> best_prefixes;
    japanese::SentenceCandidate whole_path;
    std::vector<std::string> competing_paths;
    bool exact_word = false;
    bool prefer_katakana = conversion.complete && request.raw_input.find('-') != std::string::npos;
    if (!sentence_decoder_)
        sentence_decoder_ = SharedSentenceDecoder(model_path_);
    if (sentence_decoder_ && sentence_decoder_->ready())
    {
        if (!closed && !conversion.hiragana.empty() && !conversion.pending.empty())
        {
            const auto next_kana = japanese::KanaForRomajiPrefix(conversion.pending);
            const auto words = sentence_decoder_->PrefixLemmasContinuing(conversion.hiragana, next_kana, 48);
            // If the first page only extends beyond the pending mora, offer short
            // grammatical continuations before those longer dictionary compounds.
            const auto page_end = words.begin() + (std::min)(words.size(), size_t{5});
            const bool has_short = std::any_of(words.begin(), page_end, [&](const auto &word) {
                return std::binary_search(next_kana.begin(), next_kana.end(),
                                          word.reading.substr(conversion.hiragana.size()));
            });
            // Keep well-supported short dictionary words at the front, then
            // give productive forms a place before speculative longer compounds.
            if (has_short)
                for (auto it = words.begin(); it != page_end; ++it)
                    AppendUnique(candidates, seen, request.raw_input_with_cases, it->surface, 980000 - it->word_cost,
                                 CandidateSource::Database, it->reading);
            const auto forms = sentence_decoder_->PredictWordForms(conversion.hiragana, next_kana);
            const auto append_form = [&](const auto &form) {
                AppendUnique(candidates, seen, request.raw_input_with_cases, form.text, 980000 - form.cost,
                             CandidateSource::Generated, form.completion_reading);
            };
            for (size_t i = 0; i < (std::min)(forms.size(), size_t{2}); ++i)
                append_form(forms[i]);
            // Also offer the best complete conversion one mora ahead. Decode
            // the whole reading, preserving normal word boundaries and POS costs.
            if (!has_short && !forms.empty() && conversion.hiragana.size() <= 36)
            {
                std::vector<japanese::SentenceCandidate> literal;
                for (const auto &next : next_kana)
                {
                    const auto reading = conversion.hiragana + next;
                    auto paths = sentence_decoder_->Decode(reading, 2);
                    for (auto &path : paths)
                    {
                        path.completion_reading = reading;
                        literal.push_back(std::move(path));
                    }
                }
                std::stable_sort(literal.begin(), literal.end(),
                                 [](const auto &a, const auto &b) { return a.cost < b.cost; });
                for (size_t i = 0; i < (std::min)(literal.size(), size_t{2}); ++i)
                    append_form(literal[i]);
            }
            for (size_t i = 2; i < forms.size(); ++i)
                append_form(forms[i]);
            for (const auto &lemma : words)
                AppendUnique(candidates, seen, request.raw_input_with_cases, lemma.surface, 980000 - lemma.word_cost,
                             CandidateSource::Database, lemma.reading);
        }
        japanese::JapaneseMatrixSearch search(*sentence_decoder_);
        std::vector<japanese::SentenceCandidate> continuations, lexical_completions;
        auto sentences = conversion.hiragana.empty()
                             ? search.SearchConverted(conversion, 12)
                             : search.SearchReading(conversion.hiragana, closed ? "" : conversion.pending, 12,
                                                    &best_prefixes, closed ? nullptr : &continuations,
                                                    closed ? nullptr : &lexical_completions, request.rescoring_context);
        if (!sentences.empty())
        {
            whole_path = sentences.front();
            if (!closed && whole_path.reading_length >= 15)
            {
                constexpr std::int64_t ambiguity_margin = 1500;
                for (const auto &path : sentences)
                {
                    if (path.reading_length != whole_path.reading_length ||
                        path.cost > whole_path.cost + ambiguity_margin)
                        continue;
                    competing_paths.push_back(path.text);
                    if (competing_paths.size() == 4)
                        break;
                }
            }
        }
        if (conversion.pending.empty() && !sentences.empty() && !continuations.empty())
        {
            const auto bias = EndingBias(sentences.front());
            for (auto &ending : continuations)
            {
                ending.cost += bias;
                const auto place = std::find_if(sentences.begin(), sentences.end(),
                                                [&](const auto &path) { return ending.cost < path.cost; });
                sentences.insert(place, std::move(ending));
            }
            continuations.clear();
        }
        // A bare word can have both a dictionary completion and a split into
        // smaller words. Keep its leading predictions, then show contextual alternatives.
        const auto word_count = candidates.size();
        for (const auto &candidate : continuations)
            AppendUnique(candidates, seen, request.raw_input_with_cases, candidate.text, 900000 - candidate.cost,
                         CandidateSource::Generated, candidate.completion_reading);
        const auto first_context = candidates.begin() + word_count;
        std::rotate(candidates.begin() + (std::min)(word_count, size_t{7}), first_context,
                    first_context + (std::min)(candidates.size() - word_count, size_t{3}));
        // The last n represents either ん or the start of the next syllable until nn is typed.
        const bool open_n = !closed && conversion.ambiguous_nasal && conversion.hiragana.size() > 3;
        std::vector<japanese::SentenceCandidate> grammar;
        if (!closed && conversion.hiragana.size() >= 6)
        {
            const auto base =
                open_n ? conversion.hiragana.substr(0, conversion.hiragana.size() - 3) : conversion.hiragana;
            const auto next = japanese::KanaForRomajiPrefix(open_n ? "n" : conversion.pending);
            // Match suffixes only on reachable lattice boundaries. A preceding clause is retained verbatim.
            const auto first = base.size() > 36 ? base.size() - 36 : 0;
            for (size_t start = first; start < base.size(); start += 3)
            {
                auto prefix = best_prefixes.find(start);
                if (start && prefix == best_prefixes.end())
                    continue;
                auto forms = sentence_decoder_->PredictWordForms(base.substr(start), next, true);
                for (const auto &form : forms)
                {
                    auto text = start ? prefix->second.text + form.text : form.text;
                    const bool extends = !sentences.empty() && text.size() > sentences.front().text.size() &&
                                         text.compare(0, sentences.front().text.size(), sentences.front().text) == 0;
                    if (extends || (!start && (!conversion.pending.empty() || open_n)))
                        if (std::none_of(grammar.begin(), grammar.end(),
                                         [&](const auto &row) { return row.text == text; }))
                        {
                            auto prediction = form;
                            prediction.text = std::move(text);
                            prediction.completion_reading.insert(0, base, 0, start);
                            grammar.push_back(std::move(prediction));
                        }
                }
                if (!grammar.empty())
                    break;
            }
        }
        size_t next_sentence = 0;
        // Once the reading is complete, convert what was typed before predicting
        // longer words: the best whole-reading path and exact lemmas, then
        // predictions, then the remaining sentence tail (other paths, kana
        // fallbacks and lemmas covering only a prefix of the reading). Keep the
        // prediction-first path above for pending romaji.
        if (conversion.pending.empty() && conversion.hiragana.size() >= 6)
        {
            std::int64_t weight_floor = 980000;
            const auto append_exact = [&](const std::string &text, std::int64_t weight, std::string_view reading = {}) {
                const size_t before = candidates.size();
                AppendUnique(candidates, seen, request.raw_input_with_cases, text, weight, CandidateSource::Database,
                             reading);
                if (candidates.size() != before)
                    weight_floor = (std::min)(weight_floor, weight);
            };
            if (!sentences.empty())
            {
                if (prefer_katakana && !sentences.front().isolated_long_vowel)
                {
                    const auto literal = japanese::HiraganaToKatakana(conversion.hiragana);
                    prefer_katakana = !closed && CompetingLoanwordTails(literal, sentences) &&
                                      !japanese::CompleteLoanword(literal, true).empty();
                }
                completion_base = sentences.front().text;
                const auto &best = sentences[next_sentence++];
                append_exact(best.text, 900000 - best.cost, best.completion_reading);
            }
            for (const auto &lemma : sentence_decoder_->ExactLemmas(conversion.hiragana, 16))
            {
                exact_word = true;
                prefer_katakana = false;
                append_exact(lemma.surface, 900000 - lemma.word_cost);
            }
            // A single terminal n can still introduce a na-row syllable.
            // Keep the exact nasal conversion above it; nn is unambiguous.
            if (open_n)
            {
                const auto base = conversion.hiragana.substr(0, conversion.hiragana.size() - 3);
                for (const auto &form : sentence_decoder_->PredictWordForms(base, japanese::KanaForRomajiPrefix("n")))
                    append_exact(form.text, 900000 - form.cost, form.completion_reading);
            }
            if (!exact_word)
                for (const auto &form : sentence_decoder_->PredictWordForms(conversion.hiragana, {}))
                    append_exact(form.text, 900000 - form.cost, form.completion_reading);
            // A second, plausible full reading is more useful than a guess
            // that consumes kana the user has not typed.
            while (next_sentence < sentences.size() && next_sentence < 4 &&
                   sentences[next_sentence].reading_length == conversion.hiragana.size() &&
                   sentences[next_sentence].cost <= sentences.front().cost + 1800)
            {
                const auto &alternative = sentences[next_sentence++];
                append_exact(alternative.text, 900000 - alternative.cost, alternative.completion_reading);
            }
            // Keep plausible exact conversions first. Leave completion slots for
            // words that are supported by the preceding text and typed suffix.
            if (next_sentence)
                for (const auto &completion : lexical_completions)
                    if (completion.cost <= sentences.front().cost + 3600)
                        AppendUnique(candidates, seen, request.raw_input_with_cases, completion.text,
                                     (std::min)(weight_floor, 900000 - completion.cost), CandidateSource::Generated,
                                     completion.completion_reading);
            // Predictions must not outweigh the conversions above them, or a
            // weight-based re-sort would undo this order.
            if (!closed)
                for (const auto &lemma : sentence_decoder_->LongerPrefixLemmas(conversion.hiragana, 16))
                    AppendUnique(candidates, seen, request.raw_input_with_cases, lemma.surface,
                                 (std::min)(weight_floor, 980000 - static_cast<std::int64_t>(lemma.word_cost)),
                                 CandidateSource::Database, lemma.reading);
        }
        for (; next_sentence < sentences.size(); ++next_sentence)
        {
            const auto &sentence = sentences[next_sentence];
            size_t input_length = request.raw_input_with_cases.size();
            if (sentence.reading_length != 0)
            {
                const auto length = conversion.InputLengthForHiragana(sentence.reading_length);
                // きゃ 等一次输入的假名组合不能从中间切开，否则会丢失后半个假名。
                if (!length)
                    continue;
                input_length = *length;
            }
            AppendUnique(candidates, seen, request.raw_input_with_cases.substr(0, input_length), sentence.text,
                         900000 - sentence.cost, CandidateSource::Database, sentence.completion_reading);
        }
        if (!grammar.empty())
        {
            // A fully typed dictionary entry may also admit a longer inflection.
            // Keep that exact conversion; otherwise offer the productive end first.
            size_t insert = exact_word && conversion.pending.empty() ? (std::min)(size_t{1}, candidates.size()) : 0;
            for (size_t i = 0; i < (std::min)(grammar.size(), size_t{4}); ++i)
            {
                const auto &form = grammar[i];
                const auto &word = form.text;
                if (form.uncertain_form && !conversion.pending.empty())
                    insert = (std::max)(insert, (std::min)(word_count, size_t{5}));
                const auto found = std::find_if(candidates.begin(), candidates.end(),
                                                [&](const auto &item) { return item.word == word; });
                if (found != candidates.end())
                {
                    if (found < candidates.begin() + insert)
                        continue;
                    std::rotate(candidates.begin() + insert, found, std::next(found));
                }
                else
                {
                    auto item = JapaneseItem(request.raw_input_with_cases, word, 980000, CandidateSource::Generated);
                    item.canonical_pinyin = form.completion_reading;
                    candidates.insert(candidates.begin() + insert, std::move(item));
                    seen.insert(word);
                }
                ++insert;
            }
        }
    }

    // Look up equivalent spellings in the original lexicon while preserving raw-code entries.
    std::vector<size_t> dictionary_prefix_lengths;
    const auto dictionary_code =
        japanese::DictionarySpelling(request.raw_input, conversion, &dictionary_prefix_lengths);
    const auto lookup_legacy = [&](const std::string &key) {
        BindLegacyReading(query_statement_, request.raw_input_with_cases, key);
        while (sqlite3_step(query_statement_) == SQLITE_ROW)
        {
            const auto *code = reinterpret_cast<const char *>(sqlite3_column_text(query_statement_, 0));
            const auto *value = reinterpret_cast<const char *>(sqlite3_column_text(query_statement_, 1));
            if (code && value && (!closed || code == key || code == "q" + key))
            {
                if (code == key || code == "q" + key)
                {
                    exact_word = true;
                    prefer_katakana = false;
                    if (completion_base.empty() || completion_base == conversion.hiragana)
                        completion_base = value;
                }
                AppendUnique(candidates, seen, request.raw_input_with_cases, value,
                             sqlite3_column_int64(query_statement_, 2));
            }
        }
    };
    if (ensure_query_statement())
    {
        lookup_legacy(dictionary_code);
        if (dictionary_code != request.raw_input)
            lookup_legacy(request.raw_input);
    }

    if (!conversion.hiragana.empty() && !kana_first)
    {
        // 和整句候选用同一份按键边界，hiragana 非空时 segments 一定有末段。
        const std::string converted_input =
            request.raw_input_with_cases.substr(0, conversion.segments.back().input_end);
        AppendUnique(candidates, seen, converted_input, conversion.hiragana, 1000000, CandidateSource::Generated);
        AppendUnique(candidates, seen, converted_input, japanese::HiraganaToKatakana(conversion.hiragana), 999999,
                     CandidateSource::Generated);
    }

    if (conversion.complete && !kana_first)
    {
        const auto katakana = japanese::HiraganaToKatakana(conversion.hiragana);
        if (prefer_katakana)
        {
            // An isolated ー between unrelated dictionary fragments is weak
            // evidence. A literal loanword reading preserves every typed mora.
            const auto script = std::find_if(candidates.begin(), candidates.end(),
                                             [&](const WordItem &item) { return item.word == katakana; });
            if (script != candidates.end())
                std::rotate(candidates.begin(), script, std::next(script));
            completion_base = katakana;
        }
        if (!closed && (!exact_word || completion_base == katakana || completion_base == conversion.hiragana))
        {
            const auto loanword = japanese::CompleteLoanword(katakana, prefer_katakana);
            if (!loanword.empty())
            {
                const auto existing = std::find_if(candidates.begin(), candidates.end(),
                                                   [&](const auto &item) { return item.word == loanword; });
                if (existing != candidates.end())
                    std::rotate(candidates.begin(), existing, std::next(existing));
                else
                {
                    candidates.insert(candidates.begin(), JapaneseItem(request.raw_input_with_cases, loanword, 1000000,
                                                                       CandidateSource::Generated));
                    seen.insert(loanword);
                }
            }
        }
        // Reserve the first five slots for competing full words. When a
        // loanword completion wins, keep its literal spelling within reach.
        const auto keep = prefer_katakana ? size_t{1} : (std::min)(size_t{5}, candidates.size());
        const auto after_kana =
            std::stable_partition(candidates.begin() + keep, candidates.end(), [&](const WordItem &item) {
                return item.word == conversion.hiragana || item.word == katakana;
            });
        if (!closed)
        {
            auto completion = japanese::CompleteSentence(completion_base);
            if (completion.empty() && completion_base != conversion.hiragana)
                completion = japanese::CompleteSentence(conversion.hiragana);
            if (!completion.empty() && seen.insert(completion).second)
                candidates.insert(
                    after_kana, JapaneseItem(request.raw_input_with_cases, completion, 1, CandidateSource::Generated));
        }
    }
    const auto dynamic = closed ? std::nullopt : dynamic_candidates_.get(request.raw_input);
    if (dynamic.has_value())
    {
        std::size_t insertion = std::min<std::size_t>(kana_first ? 2 : 1, candidates.size());
        for (const auto &item : *dynamic)
        {
            if (seen.insert(item.word).second)
            {
                candidates.insert(candidates.begin() + static_cast<std::ptrdiff_t>(insertion), item);
                ++insertion;
            }
        }
    }
    // Incomplete romaji can already have kana-only candidates that consume less
    // than the full input. Keep all full conversions and predictions ahead of them.
    std::stable_partition(candidates.begin(), candidates.end(), [&](const WordItem &item) {
        return item.pinyin.size() == request.raw_input_with_cases.size();
    });
    sqlite3_stmt *prefix_statement = nullptr;
    if (db_ && !conversion.segments.empty() && conversion.segments.front().input_end < request.raw_input.size())
        sqlite3_prepare_v2(db_,
                           "SELECT value FROM japanese_lexicon WHERE code IN (?1, 'q' || ?1, ?2, 'q' || ?2) "
                           "ORDER BY weight DESC, rowid ASC LIMIT 16",
                           -1, &prefix_statement, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> prefix_query(prefix_statement, sqlite3_finalize);
    // Prefer a strong typed prefix when the lattice pays much more per kana
    // to explain the remaining input. Compare incremental costs so a long
    // result does not lose simply because it covers more of the reading.
    struct PrefixOffer
    {
        std::int64_t benefit;
        size_t position;
        bool single_word;
        bool unreliable_tail;
        bool expensive_tail;
    };
    std::vector<PrefixOffer> useful_prefixes;
    for (auto it = conversion.segments.rbegin(); it != conversion.segments.rend(); ++it)
    {
        if (it->input_end >= request.raw_input_with_cases.size())
            continue;
        const auto code = request.raw_input_with_cases.substr(0, it->input_end);
        const auto reading = conversion.hiragana.substr(0, it->hiragana_end);
        const auto path = best_prefixes.find(it->hiragana_end);
        if (path != best_prefixes.end())
        {
            const auto &prefix = path->second;
            const size_t position = candidates.size();
            AppendUnique(candidates, seen, code, prefix.text, 1, CandidateSource::Generated);
            if (!closed && position != candidates.size() && !prefix.unmapped_kana && prefix.reading_length >= 6 &&
                whole_path.reading_length >= 12 && whole_path.reading_length > prefix.reading_length)
            {
                const auto used = static_cast<std::int64_t>(prefix.reading_length / 3);
                const auto left = static_cast<std::int64_t>((whole_path.reading_length - prefix.reading_length) / 3);
                const auto prefix_cost = prefix.cost / used;
                const auto suffix_cost = (whole_path.cost - prefix.cost) / left;
                constexpr std::int64_t cost_gap_per_kana = 900;
                const auto margin = exact_word ? 2 * cost_gap_per_kana : cost_gap_per_kana;
                const auto votes = std::count_if(competing_paths.begin(), competing_paths.end(), [&](const auto &text) {
                    return text.compare(0, prefix.text.size(), prefix.text) == 0;
                });
                const bool stable_start = !exact_word && left >= 2 && competing_paths.size() >= 2 && votes >= 2 &&
                                          2 * static_cast<size_t>(votes) >= competing_paths.size();
                const auto gap = suffix_cost - prefix_cost;
                if (gap >= margin || stable_start)
                {
                    const auto benefit =
                        ((std::max)(gap - margin, std::int64_t{0}) + 150 * votes) * (std::min)(used, std::int64_t{5});
                    const bool unreliable_tail =
                        whole_path.unmapped_kana >= 2 && whole_path.unmapped_kana * 2 >= static_cast<size_t>(left);
                    useful_prefixes.push_back({benefit, position, prefix.single_lemma, unreliable_tail, gap >= margin});
                }
            }
        }
        AppendUnique(candidates, seen, code, reading, 1, CandidateSource::Generated);
        AppendUnique(candidates, seen, code, japanese::HiraganaToKatakana(reading), 1, CandidateSource::Generated);
        if (prefix_query)
        {
            sqlite3_reset(prefix_query.get());
            sqlite3_bind_text(prefix_query.get(), 1, request.raw_input.data(), static_cast<int>(it->input_end),
                              SQLITE_TRANSIENT);
            sqlite3_bind_text(prefix_query.get(), 2, dictionary_code.data(),
                              static_cast<int>(dictionary_prefix_lengths[it->input_end]), SQLITE_TRANSIENT);
            while (sqlite3_step(prefix_query.get()) == SQLITE_ROW)
            {
                const auto *word = reinterpret_cast<const char *>(sqlite3_column_text(prefix_query.get(), 0));
                if (word)
                    AppendUnique(candidates, seen, code, word, 1);
            }
        }
        if (sentence_decoder_ && sentence_decoder_->ready())
            for (const auto &lemma : sentence_decoder_->ExactLemmas(reading, 16))
                AppendUnique(candidates, seen, code, lemma.surface, 1);
    }
    if (!useful_prefixes.empty())
    {
        // Keep a full-reading choice close by. Use the other slots for a
        // word and a longer phrase when both have comparable support.
        std::stable_sort(useful_prefixes.begin(), useful_prefixes.end(),
                         [](const auto &a, const auto &b) { return a.benefit > b.benefit; });
        const auto &first = useful_prefixes.front();
        const auto first_slot =
            first.unreliable_tail && !exact_word ? size_t{0} : (first.expensive_tail ? size_t{1} : size_t{2});
        const auto promote = [&](size_t position, size_t slot) {
            if (position > slot)
                std::rotate(candidates.begin() + slot, candidates.begin() + position,
                            candidates.begin() + position + 1);
        };
        promote(first.position, first_slot);
        if (useful_prefixes.size() > 1)
        {
            auto alternate =
                std::find_if(std::next(useful_prefixes.begin()), useful_prefixes.end(),
                             [&](const PrefixOffer &offer) { return offer.single_word != first.single_word; });
            if (alternate == useful_prefixes.end())
                alternate = std::next(useful_prefixes.begin());
            const auto position = alternate->position;
            const bool shifted = first.position > first_slot && position >= first_slot && position < first.position;
            promote(position + shifted, alternate->expensive_tail ? 3 : 4);
        }
    }
    return candidates;
}

std::optional<WordItem> JapaneseCandidateProvider::find_candidate(SchemeType scheme, const std::string &key,
                                                                  const std::string &value)
{
    if (scheme != SchemeType::JapaneseRomaji || !ensure_query_statement())
        return std::nullopt;
    const auto lookup = [&](const std::string &reading) -> std::optional<WordItem> {
        BindLegacyReading(query_statement_, key, reading);
        while (sqlite3_step(query_statement_) == SQLITE_ROW)
        {
            const auto *code = reinterpret_cast<const char *>(sqlite3_column_text(query_statement_, 0));
            const auto *candidate = reinterpret_cast<const char *>(sqlite3_column_text(query_statement_, 1));
            if (code && candidate && value == candidate)
            {
                auto item =
                    JapaneseItem(code, candidate, sqlite3_column_int64(query_statement_, 2), CandidateSource::Database);
                item.canonical_pinyin = code;
                return item;
            }
        }
        return std::nullopt;
    };
    if (auto original = lookup(key))
        return original;
    std::string lower = key;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const auto canonical = japanese::DictionarySpelling(lower, japanese::ConvertRomaji(lower));
    if (canonical != key)
        return lookup(canonical);
    return std::nullopt;
}

void JapaneseCandidateProvider::reset_cache()
{
    close_database();
    dynamic_candidates_.clear();
    // The sentence model is immutable and shared process-wide. Keep it warm when
    // SQLite/user-dictionary caches are reset.
}

int JapaneseCandidateProvider::create_word(SchemeType scheme, std::string code, std::string word)
{
    const auto key = japanese::DictionaryReading(code);
    return scheme == SchemeType::JapaneseRomaji && !journal_path_.empty() && !key.empty() && !word.empty() &&
                   user_dictionary::record_user_insert(journal_path_, user_dictionary::DictionaryKind::Japanese, key,
                                                       word, user_dictionary::JapaneseDefaultWeight)
               ? 0
               : -1;
}
int JapaneseCandidateProvider::update_weight_by_pinyin_and_word(SchemeType scheme, std::string code, std::string word)
{
    if (journal_path_.empty())
        return kNoMutation;
    const auto key = japanese::DictionaryReading(code);
    if (scheme != SchemeType::JapaneseRomaji || key.empty() || word.empty())
        return -1;
    JapaneseRomajiScheme input;
    const auto raw = japanese::HiraganaToRomaji(key);
    input.set_raw_input(raw, raw);
    const auto items = query(input.build_request());
    return user_dictionary::adjust_candidate_ranking(db_path_, journal_path_, "japanese:" + key, items, key, word,
                                                     "pin", 1, 1, true, nullptr,
                                                     user_dictionary::DictionaryKind::Japanese)
               ? 0
               : -1;
}
int JapaneseCandidateProvider::delete_by_pinyin_and_word(SchemeType scheme, std::string code, std::string word)
{
    const auto key = japanese::DictionaryReading(code);
    return scheme == SchemeType::JapaneseRomaji && !journal_path_.empty() && !key.empty() && !word.empty() &&
                   user_dictionary::record_delete(journal_path_, user_dictionary::DictionaryKind::Japanese, key, word)
               ? 0
               : -1;
}
int JapaneseCandidateProvider::cache_dynamic_candidate(SchemeType scheme, const std::string &code,
                                                       const std::string &word, CandidateSource source)
{
    if (scheme != SchemeType::JapaneseRomaji || code.empty() || word.empty() ||
        source != CandidateSource::CloudSuggestion)
    {
        return -1;
    }
    auto items = dynamic_candidates_.get(code).value_or(std::vector<WordItem>{});
    items.erase(
        std::remove_if(items.begin(), items.end(), [source](const WordItem &item) { return item.source == source; }),
        items.end());
    items.push_back(JapaneseItem(code, word, 1, source));
    dynamic_candidates_.insert(code, items);
    return kNoMutation;
}

int JapaneseCandidateProvider::cache_dynamic_candidate_for_request(const QueryRequest &request, const std::string &word,
                                                                   CandidateSource source)
{
    return cache_dynamic_candidate(request.scheme, request.raw_input, word, source);
}

bool JapaneseCandidateProvider::ensure_query_statement()
{
    if (query_statement_)
        return true;
    if (!db_ &&
        sqlite3_open_v2(db_path_.c_str(), &db_, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK)
    {
        close_database();
        return false;
    }
    constexpr const char *sql =
        "SELECT code, value, weight FROM japanese_lexicon "
        "WHERE code=?1 OR code=?2 OR code LIKE ?3 ESCAPE '#' OR code LIKE ?4 ESCAPE '#' "
        "ORDER BY code IN (?1, ?2, 'q' || ?1, 'q' || ?2) DESC, weight DESC, rowid ASC "
        "LIMIT MAX(64, (SELECT COUNT(*) FROM japanese_lexicon WHERE code IN (?1, ?2, 'q' || ?1, 'q' || ?2)))";
    if (sqlite3_prepare_v2(db_, sql, -1, &query_statement_, nullptr) != SQLITE_OK)
    {
        close_database();
        return false;
    }
    return true;
}

void JapaneseCandidateProvider::close_database()
{
    if (query_statement_)
    {
        sqlite3_finalize(query_statement_);
        query_statement_ = nullptr;
    }
    if (db_)
    {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}
