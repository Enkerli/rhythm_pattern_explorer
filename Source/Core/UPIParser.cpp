/*
  ==============================================================================

    Universal Pattern Input (UPI) Parser Implementation

  ==============================================================================
*/

#include "UPIParser.h"
#include "PatternEngine.h"
#include "PatternUtils.h"
#include "QuantizationEngine.h"
#include "../Platform/DebugConfig.h"
#include <cmath>
#include <random>
#include <algorithm>
#include <functional>

//==============================================================================
// Progressive offset engine support - static members

//==============================================================================
/**
    Is this string Morse, where '.' and '-' are CONTENT rather than the
    difference operator?

    `L:2,3 ...-` happened to work only because its dash was last: the
    combination splitter produced a single term and gave up. `L:2,3 ...-.`
    split into "l:2,3 ..." minus "." and returned six silent steps. The
    operator and the notation genuinely collide, so the notation wins wherever
    it is unambiguous: an explicit `m:`/`l:`/`d:` prefix, or a body made of
    nothing but dots, dashes and spaces.
*/
static bool isDotDashMorse(const juce::String& input)
{
    juce::String t = input.trim();
    if (t.endsWith("{l}") || t.endsWith("{w}"))
        t = t.substring(0, t.length() - 3).trim();
    if (t.startsWith("m:") || t.startsWith("l:") || t.startsWith("d:"))
        return true;
    return t.isNotEmpty() && t.removeCharacters(" ").containsOnly(".-");
}


// The transformer a bare '>' uses (2026-12-02): the base's own generator when the base is a single
// E(...), B(...), W(...) or D(...) (after any {accent} prefix): E(1,8)>8 gains by Euclid, B(1,8)>8 by
// Barlow, W(...) by Wolrab, D(...) by Dilcue. Any other base (digits, polygons, combinations...): Barlow,
// as before. music-suite packages/upi progressive.js and mvane yard core/upi.c read it the same way.
static char defaultTransformer (const juce::String& base)
{
    auto s = base.trim();
    if (s.startsWithChar ('{'))
    {
        const int close = s.indexOfChar ('}');
        if (close >= 0)
            s = s.substring (close + 1).trim();
    }
    if (s.length() < 4 || s[1] != '(' || ! s.endsWithChar (')'))
        return 'b';
    int depth = 0;
    for (int i = 0; i < s.length(); ++i)
    {
        const auto c = s[i];
        if (c == '(')
            ++depth;
        else if (c == ')')
        {
            if (--depth == 0 && i != s.length() - 1)
                return 'b';                     // (more than one call: a combination)
        }
        else if (depth == 0 && (c == '+' || c == '-'))
            return 'b';
    }
    const auto g = juce::CharacterFunctions::toLowerCase (s[0]);
    return (g == 'e' || g == 'b' || g == 'w' || g == 'd') ? (char) g : 'b';
}

UPIParser::ParseResult UPIParser::parse(const juce::String& input, ProgressiveTransformState& progressive)
{
    if (input.trim().isEmpty())
        return createError("Empty input");

    juce::String cleaned = cleanInput(input);

    // ── Feel suffixes: PD(…) then LS(…) ──────────────────────────────────────
    // Removed FIRST, like the accent prefix, so a '-' inside them (or a range)
    // can never be mistaken for a pattern combination. Parity with the JS in
    // packages/upi/src/upi.js.
    ParseResult feel;
    cleaned = extractMicrotiming(cleaned, feel);
    cleaned = extractLongShort(cleaned, feel);

    // A feel suffix on its own ("PD(50%)") is not a pattern. Without this it
    // fell through to the binary matcher and came back as a valid 0-step
    // pattern named "Binary: ", which reads as success everywhere downstream.
    if (cleaned.trim().isEmpty())
        return createError("No pattern before the feel suffix: " + input.trim());

    ParseResult out = parseAfterFeel(cleaned, progressive);

    // ONE funnel for the feel flags. parseAfterFeel has eight return paths
    // (progressive %, progressive +, polygon-LCM combination, general
    // combination, stringed, single, and two error paths); recording the
    // flags on a local and then returning a DIFFERENT ParseResult from one of
    // those paths is exactly the bug that made PD()/LS() inert in every host
    // while still parsing without an error. Carry them here, once, so a
    // ninth return path can never reintroduce it.
    if (feel.hasMicrotiming)
    {
        out.hasMicrotiming   = true;
        out.microtimingDepth = feel.microtimingDepth;
        out.microtimingSeed  = feel.microtimingSeed;
    }
    if (feel.hasLongShort)
    {
        out.hasLongShort    = true;
        out.longShortMin    = feel.longShortMin;
        out.longShortMax    = feel.longShortMax;
        out.longShortDepth  = feel.longShortDepth;
    }
    return out;
}

UPIParser::ParseResult UPIParser::parseAfterFeel(const juce::String& cleanedInput, ProgressiveTransformState& progressive)
{
    juce::String cleaned = cleanedInput;
    ParseResult result;

    // Check for accent pattern in curly braces
    juce::String basePattern = cleaned;
    
    if (cleaned.contains("{") && cleaned.contains("}"))
    {
        int braceStart = cleaned.indexOf("{");
        int braceEnd = cleaned.indexOf("}");
        
        if (braceStart < braceEnd && braceStart >= 0 && braceEnd >= 0)
        {
            // Extract accent pattern
            juce::String accentSection = cleaned.substring(braceStart + 1, braceEnd);
            result.hasAccentPattern = true;
            result.accentPattern = parseAccentPattern(accentSection);
            result.accentPatternName = "{" + accentSection + "}";
            
            // Remove accent section from base pattern
            basePattern = cleaned.substring(0, braceStart) + cleaned.substring(braceEnd + 1);
            basePattern = basePattern.trim();
        }
    }
    
    // Check for progressive offset patterns with % or + symbols
    // Check % first (preferred syntax), then + (legacy)
    if (basePattern.contains("%"))
    {
        int lastPercentIndex = basePattern.lastIndexOf("%");
        if (lastPercentIndex > 0)
        {
            juce::String afterPercent = basePattern.substring(lastPercentIndex + 1).trim();
            if (afterPercent.containsOnly("0123456789-") && afterPercent.isNotEmpty())
            {
                // This is a progressive offset pattern with % syntax
                juce::String basePatternOnly = basePattern.substring(0, lastPercentIndex).trim();
                int offsetValue = afterPercent.getIntValue();
                
                // Parse the base pattern
                auto baseResult = parsePattern(basePatternOnly, progressive);
                if (baseResult.isValid())
                {
                    baseResult.hasProgressiveOffset = true;
                    baseResult.initialOffset = 0;
                    baseResult.progressiveOffset = offsetValue;
                    baseResult.patternName += "%" + juce::String(offsetValue);
                    return baseResult;
                }
            }
        }
    }
    
    // Check for combinations (+ or -) in the base pattern (without accents)
    // BUT first check if + represents a progressive offset (pattern+number)
    if (basePattern.contains("+") || basePattern.contains("-"))
    {
        // Check if this is a progressive offset pattern (pattern+N) rather than pattern combination
        if (basePattern.contains("+") && basePattern.lastIndexOf("+") > 0)
        {
            int lastPlusIndex = basePattern.lastIndexOf("+");
            juce::String afterPlus = basePattern.substring(lastPlusIndex + 1).trim();
            if (afterPlus.containsOnly("0123456789-") && afterPlus.isNotEmpty())
            {
                // This is a progressive offset pattern - don't treat as combination
                // Extract base pattern and offset value
                juce::String basePatternOnly = basePattern.substring(0, lastPlusIndex).trim();
                int offsetValue = afterPlus.getIntValue();
                
                
                // Parse the base pattern
                auto baseResult = parsePattern(basePatternOnly, progressive);
                if (baseResult.isValid())
                {
                    // Don't apply the offset here - that's handled by the PatternEngine
                    // Just mark it as a progressive pattern
                    baseResult.hasProgressiveOffset = true;
                    baseResult.initialOffset = 0; // Progressive offsets start at 0
                    baseResult.progressiveOffset = offsetValue;
                    baseResult.patternName += "+" + juce::String(offsetValue);
                    
                    
                    return baseResult;
                }
            }
        }
    }
    
    // `;N` binds LOOSEST — looser than '+' and '-' — so it re-grids the WHOLE
    // expression. Handled here, ahead of the combination split, for exactly
    // that reason: "P(3,0)+P(5,0);16" is the 15-step combination re-gridded
    // onto 16, not P(3,0) combined with P(5,0);16, which lands on
    // lcm(3,16) = 48. The base re-enters parseAfterFeel so the combination
    // (and everything else) resolves before the re-grid.
    {
        int depth = 0, semi = -1;
        for (int i = 0; i < basePattern.length(); ++i)
        {
            const auto c = basePattern[i];
            if (c == '(') ++depth;
            else if (c == ')') --depth;
            else if (c == ';' && depth == 0) { semi = i; break; }
        }

        juce::String tail = semi > 0 ? basePattern.substring (semi + 1).trim() : juce::String();
        const bool ccw = tail.startsWith ("-");
        const juce::String digits = ccw ? tail.substring (1) : tail;

        if (semi > 0 && digits.isNotEmpty() && digits.containsOnly ("0123456789"))
        {
            auto baseResult = parseAfterFeel (basePattern.substring (0, semi).trim(), progressive);
            if (! baseResult.isValid()) return baseResult;

            auto quant = QuantizationEngine::quantizePattern (baseResult.pattern, digits.getIntValue(), ! ccw);
            if (quant.isValid)
            {
                auto out = createSuccess (quant.pattern,
                                          baseResult.patternName + ";" + (ccw ? "-" : "")
                                              + digits + (ccw ? juce::String::fromUTF8 ("↺")
                                                              : juce::String::fromUTF8 ("↻")));
                out.hasQuantization = true;
                out.originalStepCount = quant.originalStepCount;
                out.quantizedStepCount = quant.quantizedStepCount;
                out.quantizationClockwise = quant.isClockwise;
                out.originalOnsetCount = quant.originalOnsetCount;
                out.quantizedOnsetCount = quant.quantizedOnsetCount;
                if (result.hasAccentPattern)
                {
                    out.hasAccentPattern = true;
                    out.accentPattern = result.accentPattern;
                }
                return out;
            }
        }
    }

    // If we get here, it's not a progressive offset, so check for pattern
    // combinations. Split on TOP-LEVEL '+' and '-' (operators BETWEEN whole
    // patterns). '-' also appears inside patterns (P(3,-1), E(3,8,-2)), so only
    // split at paren depth 0. '+' = union (OR), '-' = difference (AND-NOT).
    if ((basePattern.contains("+") || basePattern.contains("-")) && !isDotDashMorse(basePattern))
    {
        std::vector<std::pair<char, juce::String>> terms; // (operator, pattern)
        {
            int depth = 0;
            juce::String curTerm;
            char op = '+'; // the first term is a union with the empty set
            for (int i = 0; i < basePattern.length(); ++i)
            {
                const juce_wchar c = basePattern[i];
                if (c == '(') ++depth;
                else if (c == ')') --depth;

                if (depth == 0 && (c == '+' || c == '-') && curTerm.trim().isNotEmpty())
                {
                    terms.push_back({ op, curTerm.trim() });
                    curTerm.clear();
                    op = static_cast<char>(c);
                }
                else
                    curTerm += c;
            }
            if (curTerm.trim().isNotEmpty()) terms.push_back({ op, curTerm.trim() });
        }

        // A purely-numeric term means this '-'/'+' is NOT a pattern combination:
        // a quantization counter ("E(5,8);-6"), a progressive offset ("pat-2"),
        // etc. Leave those for the per-pattern parser below.
        bool anyNumericTerm = false;
        for (const auto& t : terms)
            if (t.second.containsOnly("0123456789")) { anyNumericTerm = true; break; }

        if (terms.size() >= 2 && !anyNumericTerm)
        {
            // Preserve the exact polygon-LCM projection when every term is a
            // polygon joined with '+' (keeps P(3,0)+P(5,0)'s LCM behaviour).
            bool allPolygonsPlus = true;
            std::vector<int> polygonSizes;
            for (const auto& t : terms)
            {
                if (t.first != '+' || !isPolygonPattern(t.second)) { allPolygonsPlus = false; break; }
                std::regex polygonRegex(R"([Pp]\((\d+),(-?\d+)(?:,(\d+))?\))");
                std::smatch match;
                std::string s = t.second.toStdString();
                if (std::regex_search(s, match, polygonRegex))
                    polygonSizes.push_back(std::stoi(match[1].str()) * (match[3].matched ? std::stoi(match[3].str()) : 1));
                else { allPolygonsPlus = false; break; }
            }

            if (allPolygonsPlus && polygonSizes.size() >= 2)
            {
                int targetLCM = polygonSizes[0];
                for (size_t i = 1; i < polygonSizes.size(); ++i)
                    targetLCM = PatternUtils::lcm(targetLCM, polygonSizes[static_cast<int>(i)]);

                auto result = parsePolygonForCombination(terms[0].second, targetLCM);
                if (!result.isValid()) return result;
                for (size_t i = 1; i < terms.size(); ++i)
                {
                    auto nextResult = parsePolygonForCombination(terms[static_cast<int>(i)].second, targetLCM);
                    if (!nextResult.isValid()) return nextResult;
                    for (int j = 0; j < targetLCM; ++j)
                        result.pattern[static_cast<size_t>(j)] = result.pattern[static_cast<size_t>(j)] || nextResult.pattern[static_cast<size_t>(j)];
                }
                result.patternName = "Combined: " + cleaned;
                result.stepCount = targetLCM;
                return result;
            }

            // General combination: union (+) / difference (-) on a shared cycle.
            //
            // Every operand is a SHAPE spanning that cycle once, so each is
            // PROJECTED onto the LCM — its onsets scaled to the new length —
            // rather than repeated to fill it. This is the all-polygon rule
            // above (P(3,0)+P(5,0) -> lcm 15) generalised to every term, and
            // it is what makes combination a geometry: P(3,1)+P(5,0)+P(2,5)
            // is perfectly balanced across 30 steps only because each polygon
            // spans the cycle once. Tiling breaks that — a bare polygon
            // repeated to fill the LCM is solid onsets — which is why the
            // README's own example E(3,8)+P(4,0) came back as eight onsets
            // instead of 10111010, and E(3,8)+P(3,0) as a 24-step drone
            // instead of 100000001100000010100000.
            //
            // A bare polygon also has no step grid of its own: P(3,0) means
            // "three evenly spaced vertices", not the three-step pattern 111.
            // Its natural length here is its vertex count. Anything else —
            // including P(k,off,n), which states its own — uses its step count.
            std::vector<ParseResult> parsed (terms.size());
            std::vector<int> naturalLen (terms.size(), 0);
            std::vector<bool> isBarePolygon (terms.size(), false);
            {
                // A bare polygon: P(sides,offset) with no third argument. Its
                // natural length is its vertex count.
                std::regex barePolygonRegex (R"(^[Pp]\((\d+),(-?\d+)\)$)");
                for (size_t i = 0; i < terms.size(); ++i)
                {
                    std::smatch m;
                    std::string s = terms[i].second.trim().toStdString();
                    if (std::regex_match (s, m, barePolygonRegex))
                    {
                        isBarePolygon[i] = true;
                        naturalLen[i] = std::stoi (m[1].str());
                        continue;
                    }
                    parsed[i] = parsePattern (terms[i].second, progressive);
                    if (!parsed[i].isValid()) return parsed[i];
                    naturalLen[i] = static_cast<int> (parsed[i].pattern.size());
                }
            }

            int targetLen = juce::jmax (1, naturalLen[0]);
            for (size_t i = 1; i < terms.size(); ++i)
                targetLen = PatternUtils::lcm (targetLen, juce::jmax (1, naturalLen[i]));

            auto termPattern = [&] (size_t i) -> std::vector<bool>
            {
                // Same scaling either way: a k-gon is just a pattern whose k
                // onsets are its k steps, so parsePolygon's round(i*L/k) and
                // the loop below agree.
                if (isBarePolygon[i])
                    return parsePolygonForCombination (terms[i].second, targetLen).pattern;

                const auto& src = parsed[i].pattern;
                const int n = juce::jmax (1, (int) src.size());
                std::vector<bool> projected ((size_t) targetLen, false);
                for (int j = 0; j < n; ++j)
                    if (src[(size_t) j])
                        projected[(size_t) (((int) std::llround ((double) j * targetLen / n)) % targetLen)] = true;
                return projected;
            };

            ParseResult result = createSuccess (termPattern (0), "Combined: " + cleaned);
            for (size_t i = 1; i < terms.size(); ++i)
            {
                auto next = termPattern (i);
                const bool isAddition = (terms[i].first == '+');
                for (int j = 0; j < targetLen; ++j)
                    result.pattern[(size_t) j] = isAddition
                        ? (result.pattern[(size_t) j] || next[(size_t) j])
                        : (result.pattern[(size_t) j] && !next[(size_t) j]);
            }
            result.patternName = "Combined: " + cleaned;
            result.stepCount = targetLen;
            return result;
        }
    }
    
    // PATTERN BOUNDARY LOGIC: Handle space-separated pattern concatenation
    // This splits input on spaces and concatenates the resulting patterns.
    // IMPORTANT: Add exceptions here for patterns that contain meaningful spaces:
    // - L: notation (L:1,3 .-) uses space to separate durations from morse code
    // - Transformation prefixes (rev, comp, etc.) may contain spaces
    // - Future patterns with internal spaces should be added to the exclusion list
    // NOTE: every prefix whose syntax contains a SPACE must be excluded here,
    // or it gets split and concatenated as separate patterns. `d:` is the
    // webapp's spelling of `l:` and was missing — "D:2,3 ...-" was silently
    // becoming "d:2,3" + "...-" and producing nonsense (0011110).
    if (cleaned.contains(" ") && !hasTransformationPrefix(cleaned)
        && !cleaned.startsWith("l:") && !cleaned.startsWith("d:"))
    {
        auto parts = tokenize(cleaned, " ");
        if (parts.size() > 1)
        {
            std::vector<bool> stringed;
            for (const auto& part : parts)
            {
                auto result = parsePattern(part.trim(), progressive);
                if (result.isValid())
                {
                    stringed.insert(stringed.end(), result.pattern.begin(), result.pattern.end());
                }
            }
            if (!stringed.empty())
            {
                auto result = createSuccess(stringed, "Stringed Pattern");
                result.type = ParseResult::Stringed;
                return result;
            }
        }
    }
    
    // Parse as single pattern (using basePattern without accents)
    auto patternResult = parsePattern(basePattern, progressive);
    if (patternResult.isValid())
    {
        patternResult.type = ParseResult::Single;
        
        // Merge accent information with pattern result
        if (result.hasAccentPattern)
        {
            patternResult.hasAccentPattern = result.hasAccentPattern;
            patternResult.accentPattern = result.accentPattern;
            patternResult.accentPatternName = result.accentPatternName;
        }
    }
    return patternResult;
}

UPIParser::ParseResult UPIParser::parsePattern(const juce::String& input, ProgressiveTransformState& progressive)
{
    juce::String cleaned = cleanInput(input);

    // Shorthand names FIRST — they are letters, so the (greedy) Morse matcher
    // below would otherwise swallow "tresillo"/"cinquillo"/"tri"/… as Morse.
    if (cleaned == "tri")       return parsePattern("P(3,0)", progressive);
    if (cleaned == "pent")      return parsePattern("P(5,0)", progressive);
    if (cleaned == "hex")       return parsePattern("P(6,0)", progressive);
    if (cleaned == "hept")      return parsePattern("P(7,0)", progressive);
    if (cleaned == "oct")       return parsePattern("P(8,0)", progressive);
    if (cleaned == "tresillo")  return parsePattern("E(3,8)", progressive);
    if (cleaned == "cinquillo") return parsePattern("E(5,8)", progressive);

    // Handle transformations first
    if (cleaned.startsWith("~") || cleaned.startsWith("inv "))
    {
        juce::String basePattern = cleaned.startsWith("~") ? 
            cleaned.substring(1).trim() : 
            cleaned.substring(4).trim();
        
        auto baseResult = parsePattern(basePattern, progressive);
        if (baseResult.isValid())
        {
            auto inverted = PatternUtils::invertPattern(baseResult.pattern);
            return createSuccess(inverted, "Inverted " + baseResult.patternName);
        }
    }
    
    if (cleaned.startsWith("rev "))
    {
        auto baseResult = parsePattern(cleaned.substring(4).trim(), progressive);
        if (baseResult.isValid())
        {
            auto reversed = PatternUtils::reversePattern(baseResult.pattern);
            return createSuccess(reversed, "Reversed " + baseResult.patternName);
        }
    }
    
    if (cleaned.startsWith("comp "))
    {
        auto baseResult = parsePattern(cleaned.substring(5).trim(), progressive);
        if (baseResult.isValid())
        {
            auto complement = PatternUtils::complementPattern(baseResult.pattern);
            return createSuccess(complement, "Complement " + baseResult.patternName);
        }
    }
    
    // Handle rotation: pattern@steps
    if (cleaned.contains("@"))
    {
        auto parts = tokenize(cleaned, "@");
        if (parts.size() == 2)
        {
            auto baseResult = parsePattern(parts[0].trim(), progressive);
            int rotationSteps = parts[1].trim().getIntValue();
            if (baseResult.isValid())
            {
                // Negate rotation to make positive rotations go clockwise (webapp standard)
                auto rotated = PatternUtils::rotatePattern(baseResult.pattern, -rotationSteps);
                return createSuccess(rotated, baseResult.patternName + "@" + juce::String(rotationSteps));
            }
        }
    }
    
    // Handle quantization: pattern;steps or pattern;-steps (Lascabettes-style)
    if (QuantizationEngine::hasQuantizationNotation(cleaned))
    {
        
        auto quantParams = QuantizationEngine::parseQuantizationNotation(cleaned);
        if (quantParams.isValid)
        {
 
            
            // Parse the base pattern first
            auto baseResult = parsePattern(quantParams.patternPart, progressive);
            if (baseResult.isValid())
            {
                // Apply quantization to the parsed pattern
                auto quantResult = QuantizationEngine::quantizePattern(
                    baseResult.pattern, 
                    quantParams.newStepCount, 
                    quantParams.clockwise
                );
                
                if (quantResult.isValid)
                {
                    // Create success result with quantized pattern
                    juce::String directionSymbol = quantParams.clockwise ? "↻" : "↺";
                    juce::String quantizedName = baseResult.patternName + ";" + 
                                               juce::String(quantParams.clockwise ? "" : "-") + 
                                               juce::String(quantParams.newStepCount) + directionSymbol;
                    
                    auto result = createSuccess(quantResult.pattern, quantizedName);
                    
                    // Add quantization metadata
                    result.hasQuantization = true;
                    result.originalStepCount = quantResult.originalStepCount;
                    result.quantizedStepCount = quantResult.quantizedStepCount;
                    result.quantizationClockwise = quantResult.isClockwise;
                    result.originalOnsetCount = quantResult.originalOnsetCount;
                    result.quantizedOnsetCount = quantResult.quantizedOnsetCount;
                    
                    // Preserve any accent pattern from base result
                    if (baseResult.hasAccentPattern)
                    {
                        result.hasAccentPattern = baseResult.hasAccentPattern;
                        result.accentPattern = baseResult.accentPattern;
                        result.accentPatternName = baseResult.accentPatternName;
                    }
                    
                    
                    return result;
                }
                else
                {
                    return createError("Quantization failed: " + quantResult.errorMessage);
                }
            }
            else
            {
                return createError("Invalid base pattern for quantization: " + quantParams.patternPart);
            }
        }
        else
        {
            return createError("Invalid quantization notation: " + quantParams.errorMessage);
        }
    }
    
    // Handle progressive transformations: patternB>target, patternW>target, etc.
    if (cleaned.contains(">"))
    {
        auto parts = tokenize(cleaned, ">");
        if (parts.size() == 2)
        {
            juce::String basePattern = parts[0].trim();
            int targetOnsets = parts[1].trim().getIntValue();
            
            
            
            // Extract transformer type (B, W, E, D) and remove it from base pattern.
            // No letter (2026-12-02): the base's own generator's, so E(1,8)>8 gains by Euclid
            // and B(1,8)>8 by Barlow; Barlow for any other base (defaultTransformer).
            char transformerType = 0;
            if (basePattern.length() > 1)
            {
                char lastChar = basePattern[basePattern.length() - 1];
                if (lastChar == 'b' || lastChar == 'B') transformerType = 'b';
                else if (lastChar == 'w' || lastChar == 'W') transformerType = 'w';
                else if (lastChar == 'e' || lastChar == 'E') transformerType = 'e';
                else if (lastChar == 'd' || lastChar == 'D') transformerType = 'd';
                
                // Remove transformer letter from base pattern IMMEDIATELY
                if (lastChar == 'b' || lastChar == 'B' || lastChar == 'w' || lastChar == 'W' ||
                    lastChar == 'e' || lastChar == 'E' || lastChar == 'd' || lastChar == 'D')
                {
                    basePattern = basePattern.dropLastCharacters(1);
                }
            }
            if (transformerType == 0)
                transformerType = defaultTransformer (basePattern);
            
            
            
            auto baseResult = parsePattern(basePattern, progressive);
            if (baseResult.isValid())
            {
                
                
                // Apply progressive transformation with target onset count
                auto transformed = applyProgressiveTransformation(baseResult.pattern, transformerType, targetOnsets, progressive);
                
                
                auto result = createSuccess(transformed, "Progressive: " + cleaned);
                
                // Mark as progressive transformation so the UI knows to track progression steps.
                //
                // hasProgressiveOffset here means "count my steps", not "rotate
                // me" — the pattern returned above is ALREADY the transformed
                // one. Anything that rotates by progressiveOffset must check
                // hasProgressiveTransform first and leave this alone.
                result.hasProgressiveTransform = true;
                result.hasProgressiveOffset = true;
                result.initialOffset = 0;  // Progressive transformations don't use offset
                result.progressiveOffset = 1;  // Each trigger advances by 1 step
                
                // Store the pattern key for step tracking
                result.progressivePatternKey = PatternUtils::patternToBinary(baseResult.pattern) + juce::String(transformerType) + juce::String(targetOnsets);
                
                return result;
            }
        }
    }
    
    // Parse core pattern types
    if (isEuclideanPattern(cleaned))
    {
        // E(onsets,steps) or E(onsets,steps,offset) or E(onsets,steps)@initial#progressive - case insensitive
        std::regex euclideanRegex(R"([Ee]\((\d+),(\d+)(?:,(-?\d+))?\)(?:@(-?\d+)#(-?\d+))?)");
        std::smatch match;
        std::string inputStr = cleaned.toStdString();
        
        if (std::regex_search(inputStr, match, euclideanRegex))
        {
            int onsets = std::stoi(match[1].str());
            int steps = std::stoi(match[2].str());
            int offset = match[3].matched ? std::stoi(match[3].str()) : 0;
            
            // Check for progressive offset syntax @initial>progressive
            bool hasProgressiveOffset = match[4].matched && match[5].matched;
            int initialOffset = hasProgressiveOffset ? std::stoi(match[4].str()) : offset;
            int progressiveOffset = hasProgressiveOffset ? std::stoi(match[5].str()) : 0;
            
            // Use current progressive offset if this is a progressive pattern and engine is tracking state
            // Read the offset from the engine THIS parse belongs to (the
            // processor's for mono, the lane's for a lane) rather than from a
            // process-wide pointer — see ProgressiveTransformState::offsetEngine.
            int effectiveOffset = initialOffset;
            if (hasProgressiveOffset && progressive.offsetEngine != nullptr)
                effectiveOffset = progressive.offsetEngine->getCurrentOffset();
            
            auto pattern = parseEuclidean(onsets, steps, effectiveOffset);
            auto result = createSuccess(pattern, "E(" + juce::String(onsets) + "," + juce::String(steps) + 
                               (initialOffset != 0 || hasProgressiveOffset ? 
                                (hasProgressiveOffset ? "@" + juce::String(initialOffset) + "#" + juce::String(progressiveOffset) :
                                 "," + juce::String(offset)) : "") + ")");
            
            // Set progressive offset information
            result.hasProgressiveOffset = hasProgressiveOffset;
            result.initialOffset = initialOffset;
            result.progressiveOffset = progressiveOffset;
            
            return result;
        }
    }
    
    if (isPolygonPattern(cleaned))
    {
        // P(sides,offset) or P(sides,offset,steps) - case insensitive
        std::regex polygonRegex(R"([Pp]\((\d+),(\d+)(?:,(\d+))?\))");
        std::smatch match;
        std::string inputStr = cleaned.toStdString();
        
        if (std::regex_search(inputStr, match, polygonRegex))
        {
            int sides = std::stoi(match[1].str());
            int offset = std::stoi(match[2].str());
            int multiplier = match[3].matched ? std::stoi(match[3].str()) : 1;
            int steps = sides * multiplier;
            
            auto pattern = parsePolygon(sides, offset, steps);
            return createSuccess(pattern, "P(" + juce::String(sides) + "," + juce::String(offset) + 
                               (match[3].matched ? "," + juce::String(multiplier) : "") + ")");
        }
    }
    
    if (isBinaryPattern(cleaned))
    {
        // Remove 'b' prefix if present
        juce::String binaryStr = cleaned.startsWith("b") ? cleaned.substring(1) : cleaned;
        
        // Check for explicit step count: pattern:steps
        if (binaryStr.contains(":"))
        {
            auto parts = tokenize(binaryStr, ":");
            if (parts.size() == 2 && !parts[1].trim().isEmpty())
            {
                int stepCount = parts[1].trim().getIntValue();
                if (stepCount > 0) // Validate that step count is positive
                {
                    auto pattern = parseBinary(parts[0].trim(), stepCount);
                    return createSuccess(pattern, "Binary: " + parts[0].trim());
                }
            }
            // If colon is present but step count is invalid, fall back to implicit length
        }
        else
        {
            auto pattern = parseBinary(binaryStr);
            return createSuccess(pattern, "Binary: " + binaryStr);
        }
    }
    
    // Check for numeric patterns using generic handler
    static const NumericPatternInfo numericPatterns[] = {
        {"0x", NumericBase::Hexadecimal, "0123456789ABCDEFabcdef"},
        {"0o", NumericBase::Octal, "01234567"},
        {"d", NumericBase::Decimal, "0123456789"},
        {"o", NumericBase::Octal, "01234567"}
    };
    
    for (const auto& info : numericPatterns)
    {
        if (isNumericPattern(cleaned, info))
        {
            return parseNumericPattern(cleaned, info, 0); // 0 = auto-calculate steps
        }
    }
    
    if (isArrayPattern(cleaned))
    {
        // [0,3,6]:8 format
        auto pattern = parseArray(cleaned);
        return createSuccess(pattern, "Array: " + cleaned);
    }
    
    // ── Additive / aksak meters: A(2,2,2,3) ──────────────────────────────────
    // A bar built from beat GROUPS, one onset starting each. The Balkan 9/8
    // counted short-short-short-long is A(2,2,2,3). More general than the
    // two-value L:/D: form, which can only say "short" or "long".
    if (cleaned.startsWithIgnoreCase("a(") && cleaned.endsWith(")"))
    {
        juce::String body = cleaned.substring(2, cleaned.length() - 1).trim();
        juce::StringArray groups;
        groups.addTokens(body, ",", "");
        std::vector<bool> pattern;
        bool ok = groups.size() > 0;
        for (const auto& gRaw : groups)
        {
            const juce::String g = gRaw.trim();
            if (g.isEmpty() || ! g.containsOnly("0123456789")) { ok = false; break; }
            const int len = g.getIntValue();
            if (len < 1) { ok = false; break; }
            pattern.push_back(true);
            for (int i = 1; i < len; ++i) pattern.push_back(false);
        }
        if (ok && ! pattern.empty())
            return createSuccess(pattern, "A(" + body.removeCharacters(" ") + ")");
    }

    bool morseCheck = isMorsePattern(cleaned);
    
    if (morseCheck)
    {
        // L: CUSTOM DURATION MORSE PATTERNS
        // Format: L:short,long morseCode (e.g., L:1,3 .-- or L:2,4 SOS)
        // This allows custom step counts for dots (short) and dashes (long)
        // instead of the default 1:2 ratio used by regular Morse patterns
        // Check for accent patterns: {l} or {w} suffix
        char accentMode = 0; // 0=none, 'l'=letter, 'w'=word
        juce::String codeWithoutAccent = cleaned;
        
        if (cleaned.endsWith("{l}"))
        {
            accentMode = 'l';
            codeWithoutAccent = cleaned.substring(0, cleaned.length() - 3);
        }
        else if (cleaned.endsWith("{w}"))
        {
            accentMode = 'w';
            codeWithoutAccent = cleaned.substring(0, cleaned.length() - 3);
        }
        
        // `L:s,l` is this engine's spelling; `D:s,l` is the webapp's (and the
        // original Rhythm Pattern Explorer's documented "Custom Durations").
        // Both are accepted everywhere so a pattern written in one place plays
        // in the other — the divergence was silent and cost real confusion.
        if (codeWithoutAccent.startsWith("l:") || codeWithoutAccent.startsWith("d:"))
        {
            // Parse L:short,long / D:short,long pattern format
            juce::String params = codeWithoutAccent.substring(2).trim();
            int spacePos = params.indexOfChar(' ');
            if (spacePos > 0)
            {
                juce::String durationsStr = params.substring(0, spacePos);
                juce::String morseCode = params.substring(spacePos + 1).trim();
                
                // Parse short,long durations
                int commaPos = durationsStr.indexOfChar(',');
                if (commaPos > 0)
                {
                    int shortDuration = durationsStr.substring(0, commaPos).getIntValue();
                    int longDuration = durationsStr.substring(commaPos + 1).getIntValue();
                    
                    if (shortDuration > 0 && longDuration > 0)
                    {
                        if (accentMode != 0)
                        {
                            // L: with accents
                            auto result = parseMorseWithAccents(morseCode, accentMode, shortDuration, longDuration);
                            auto parseResult = createSuccess(result.first, "L:" + juce::String(shortDuration) + "," + juce::String(longDuration) + " " + morseCode + "{" + juce::String::charToString(accentMode) + "}");
                            parseResult.hasAccentPattern = true;
                            parseResult.accentPattern = result.second;
                            parseResult.accentPatternName = "{" + juce::String::charToString(accentMode) + "}";
                            return parseResult;
                        }
                        else
                        {
                            // L: without accents
                            auto pattern = parseMorseWithDurations(morseCode, shortDuration, longDuration);
                            return createSuccess(pattern, "L:" + juce::String(shortDuration) + "," + juce::String(longDuration) + " " + morseCode);
                        }
                    }
                }
            }
            return createError("Invalid L: format. Use L:short,long pattern (e.g., L:1,3 .-)");
        }
        else
        {
            // M:SOS or direct morse like -.-- 
            juce::String morseCode = codeWithoutAccent;
            if (codeWithoutAccent.startsWith("m:"))
            {
                morseCode = codeWithoutAccent.substring(2).trim();
            }
            
            if (accentMode != 0)
            {
                // M: with accents
                auto result = parseMorseWithAccents(morseCode, accentMode);
                auto parseResult = createSuccess(result.first, "Morse: " + morseCode + "{" + juce::String::charToString(accentMode) + "}");
                parseResult.hasAccentPattern = true;
                parseResult.accentPattern = result.second;
                parseResult.accentPatternName = "{" + juce::String::charToString(accentMode) + "}";
                return parseResult;
            }
            else
            {
                // M: without accents
                auto pattern = parseMorse(morseCode);
                return createSuccess(pattern, "Morse: " + morseCode);
            }
        }
    }
    
    if (isRandomPattern(cleaned))
    {
        // R(onsets,steps) or R(r,steps) - case insensitive
        std::regex randomRegex(R"([Rr]\(([r\d]+),(\d+)\))");
        std::smatch match;
        std::string inputStr = cleaned.toStdString();
        
        if (std::regex_search(inputStr, match, randomRegex))
        {
            juce::String onsetsStr = juce::String(match[1].str());
            int steps = std::stoi(match[2].str());
            
            if (onsetsStr == "r")
            {
                // Bell curve random
                int onsets = steps / 3 + (rand() % (steps / 2)); // Rough bell curve
                auto pattern = parseRandom(onsets, steps);
                return createSuccess(pattern, "R(r," + juce::String(steps) + ")");
            }
            else
            {
                int onsets = onsetsStr.getIntValue();
                auto pattern = parseRandom(onsets, steps);
                return createSuccess(pattern, "R(" + juce::String(onsets) + "," + juce::String(steps) + ")");
            }
        }
    }
    
    if (isBarlowPattern(cleaned))
    {
        // B(onsets,steps) - Generate Barlow indispensability pattern
        std::regex barlowRegex(R"([Bb]\((\d+),(\d+)\))");
        std::smatch match;
        std::string inputStr = cleaned.toStdString();
        
        if (std::regex_search(inputStr, match, barlowRegex))
        {
            int onsets = std::stoi(match[1].str());
            int steps = std::stoi(match[2].str());
            
            // Create base pattern with single onset and transform to target using Barlow
            std::vector<bool> basePattern(steps, false);
            basePattern[0] = true; // Start with downbeat
            
            auto pattern = PatternUtils::generateBarlowTransformation(basePattern, onsets, false);
            return createSuccess(pattern, "B(" + juce::String(onsets) + "," + juce::String(steps) + ")");
        }
    }
    
    if (isWolrabPattern(cleaned))
    {
        // W(onsets,steps) - Generate Wolrab (anti-Barlow) pattern 
        std::regex wolrabRegex(R"([Ww]\((\d+),(\d+)\))");
        std::smatch match;
        std::string inputStr = cleaned.toStdString();
        
        if (std::regex_search(inputStr, match, wolrabRegex))
        {
            int onsets = std::stoi(match[1].str());
            int steps = std::stoi(match[2].str());
            
            // Create base pattern with single onset and transform to target using Wolrab
            std::vector<bool> basePattern(steps, false);
            basePattern[0] = true; // Start with downbeat
            
            auto pattern = PatternUtils::generateBarlowTransformation(basePattern, onsets, true); // true = Wolrab mode
            return createSuccess(pattern, "W(" + juce::String(onsets) + "," + juce::String(steps) + ")");
        }
    }
    
    if (isDilcuePattern(cleaned))
    {
        // D(onsets,steps) - Generate Dilcue (anti-Euclidean) pattern
        std::regex dilcueRegex(R"([Dd]\((\d+),(\d+)\))");
        std::smatch match;
        std::string inputStr = cleaned.toStdString();
        
        if (std::regex_search(inputStr, match, dilcueRegex))
        {
            int onsets = std::stoi(match[1].str());
            int steps = std::stoi(match[2].str());
            
            auto pattern = PatternUtils::generateEuclideanTransformation(std::vector<bool>(steps, false), onsets, true); // true = anti-Euclidean
            return createSuccess(pattern, "D(" + juce::String(onsets) + "," + juce::String(steps) + ")");
        }
    }
    
    // (Shorthand names — tri/pent/hex/hept/oct, tresillo, cinquillo — are handled
    // at the top of parsePattern, before the Morse matcher.)

    // Try decimal parsing if it's just a number
    if (cleaned.containsOnly("0123456789"))
    {
        uint64_t decimal = static_cast<uint64_t>(cleaned.getLargeIntValue());
        // Exactly the steps the number needs. This used to be floored at 8 —
        // added back when everything in sight was an 8-step pattern — but
        // padding is what `:N` is for, and a notation that yields 3 steps
        // should give 3 steps. `73` is 7 steps, `73:12` is 12.
        int targetSteps = decimal > 0 ? static_cast<int>(std::ceil(std::log2(static_cast<double>(decimal) + 1))) : 1;
        auto pattern = parseDecimal(decimal, targetSteps);
        return createSuccess(pattern, "Decimal: " + cleaned);
    }
    
    return createError("Unrecognized pattern format: " + cleaned);
}

//==============================================================================
// Core pattern generators

std::vector<bool> UPIParser::parseEuclidean(int onsets, int steps, int offset)
{
    auto pattern = PatternUtils::bjorklundAlgorithm(onsets, steps);
    if (offset != 0)
    {
        // Negate offset to make positive offsets go clockwise (webapp standard)
        pattern = PatternUtils::rotatePattern(pattern, -offset);
    }
    return pattern;
}

std::vector<bool> UPIParser::parsePolygon(int sides, int offset, int totalSteps)
{
    if (totalSteps == 0) 
        totalSteps = sides;
    
    std::vector<bool> pattern(totalSteps, false);
    
    // Place polygon vertices with proper spacing
    for (int i = 0; i < sides; ++i)
    {
        // Calculate position with floating point for accuracy, then round
        double exactPos = (double)(i * totalSteps) / sides;
        int pos = ((int)std::round(exactPos) + offset) % totalSteps;
        if (pos < 0) pos += totalSteps; // Handle negative modulo
        
        if (pos >= 0 && pos < totalSteps)
            pattern[pos] = true;
    }
    
    return pattern;
}

std::vector<bool> UPIParser::parseBinary(const juce::String& binaryStr, int stepCount)
{
    std::vector<bool> pattern;
    int actualSteps = stepCount > 0 ? stepCount : binaryStr.length();
    pattern.reserve(actualSteps);
    
    for (int i = 0; i < actualSteps; ++i)
    {
        if (i < binaryStr.length())
        {
            pattern.push_back(binaryStr[i] == '1');
        }
        else
        {
            pattern.push_back(false);
        }
    }
    
    return pattern;
}

std::vector<bool> UPIParser::parseArray(const juce::String& arrayStr, int stepCount)
{
    // Parse [0,3,6]:8 format
    juce::String processed = arrayStr;
    int explicitSteps = stepCount; // Use provided stepCount as default
    
    // Look for explicit step count after ]:
    if (processed.contains("]:"))
    {
        int colonPos = processed.indexOf("]:");
        if (colonPos >= 0)
        {
            juce::String stepCountStr = processed.substring(colonPos + 2).trim();
            explicitSteps = stepCountStr.getIntValue();
            processed = processed.substring(0, colonPos + 1); // Keep the closing bracket
        }
    }
    
    // Remove brackets
    processed = processed.removeCharacters("[]");
    
    auto positions = tokenize(processed, ",");
    std::vector<int> onsetPositions;
    
    for (const auto& pos : positions)
    {
        onsetPositions.push_back(pos.trim().getIntValue());
    }
    
    if (onsetPositions.empty())
        return {};
    
    // No explicit `:N` — the pattern is exactly long enough to hold its last
    // onset. Formerly floored at 8; padding is what `:N` is for, so [0,2] is
    // 3 steps and [0,2]:8 is 8.
    if (explicitSteps <= 0)
        explicitSteps = *std::max_element(onsetPositions.begin(), onsetPositions.end()) + 1;
    
    std::vector<bool> pattern(explicitSteps, false);
    for (int pos : onsetPositions)
    {
        if (pos >= 0 && pos < explicitSteps)
            pattern[pos] = true;
    }
    
    return pattern;
}

std::vector<bool> UPIParser::parseRandom(int onsets, int steps)
{
    std::vector<bool> pattern(steps, false);
    std::random_device rd;
    std::mt19937 gen(rd());
    
    // Randomly place onsets
    std::vector<int> positions;
    for (int i = 0; i < steps; ++i)
        positions.push_back(i);
    
    std::shuffle(positions.begin(), positions.end(), gen);
    
    for (int i = 0; i < std::min(onsets, steps); ++i)
    {
        pattern[positions[i]] = true;
    }
    
    return pattern;
}

std::vector<bool> UPIParser::parseDecimal(uint64_t decimal, int stepCount)
{
    // Leftmost = LSB (suite-wide convention): step k is bit k, so a value's
    // low bit lands on the FIRST step. 1000 = 0x1, 0001 = 0x8,
    // tresillo 10010010 has value 73 (hex 0x94). decimal = Σ step[k]·2^k.
    std::vector<bool> pattern(stepCount, false);
    unsigned long long value = decimal;
    for (int i = 0; i < stepCount && value > 0; ++i)
    {
        pattern[static_cast<size_t>(i)] = (value & 1ULL) != 0;
        value >>= 1;
    }
    
    return pattern;
}

std::vector<bool> UPIParser::parseMorse(const juce::String& morseStr)
{
    std::vector<bool> pattern;
    
    // Simple morse code mapping
    juce::String processed = morseStr.toLowerCase();
    
    // Handle common morse patterns and letter-to-morse conversion
    if (processed == "sos")
        processed = "...---...";
    else if (processed == "cq")
        processed = "-.-.--.-";
    else {
        // Multi-character letter sequence conversion
        juce::String morseCode = "";
        bool hasValidLetters = false;
        
        for (int i = 0; i < processed.length(); ++i) {
            char letter = processed[i];
            juce::String letterMorse = "";
            
            switch (letter) {
                case 'a': letterMorse = ".-"; break;
                case 'b': letterMorse = "-..."; break;
                case 'c': letterMorse = "-.-."; break;
                case 'd': letterMorse = "-.."; break;
                case 'e': letterMorse = "."; break;
                case 'f': letterMorse = "..-."; break;
                case 'g': letterMorse = "--."; break;
                case 'h': letterMorse = "...."; break;
                case 'i': letterMorse = ".."; break;
                case 'j': letterMorse = ".---"; break;
                case 'k': letterMorse = "-.-"; break;
                case 'l': letterMorse = ".-.."; break;
                case 'm': letterMorse = "--"; break;
                case 'n': letterMorse = "-."; break;
                case 'o': letterMorse = "---"; break;
                case 'p': letterMorse = ".--."; break;
                case 'q': letterMorse = "--.-"; break;
                case 'r': letterMorse = ".-."; break;
                case 's': letterMorse = "..."; break;
                case 't': letterMorse = "-"; break;
                case 'u': letterMorse = "..-"; break;
                case 'v': letterMorse = "...-"; break;
                case 'w': letterMorse = ".--"; break;
                case 'x': letterMorse = "-..-"; break;
                case 'y': letterMorse = "-.--"; break;
                case 'z': letterMorse = "--.."; break;
                default: 
                    // Keep non-letters as-is (for direct morse like '.-')
                    letterMorse = juce::String::charToString(letter);
                    break;
            }
            
            if (letterMorse != juce::String::charToString(letter)) {
                hasValidLetters = true;
            }
            
            morseCode += letterMorse;
            
            // Note: No spaces between letters for direct concatenation
            // This allows patterns like "AL" -> ".-" + ".-.." = "110" + "11011" = "11011011"
        }
        
        // Only use converted morse if we found valid letters
        if (hasValidLetters) {
            processed = morseCode;
        }
    }
    
    // Convert morse to pattern (. = short onset, - = long onset, space = rest)
    for (int i = 0; i < processed.length(); ++i)
    {
        char c = processed[i];
        if (c == '.')
        {
            pattern.push_back(true);   // Short onset
        }
        else if (c == '-')
        {
            pattern.push_back(true);   // Long onset 
            pattern.push_back(false);  // Add extra rest for length
        }
        else if (c == ' ')
        {
            pattern.push_back(false);  // Rest
        }
    }
    
    // Allow natural Morse code length without forced padding
    
    return pattern;
}

std::vector<bool> UPIParser::parseMorseWithDurations(const juce::String& morseStr, int shortDuration, int longDuration)
{
    std::vector<bool> pattern;
    
    
    // Simple morse code mapping with custom durations
    juce::String processed = morseStr.toLowerCase();
    
    // Handle common morse patterns and letter-to-morse conversion (same as parseMorse)
    if (processed == "sos")
        processed = "...---...";
    else if (processed == "cq")
        processed = "-.-.--.-";
    else {
        // Multi-character letter sequence conversion
        juce::String morseCode = "";
        bool hasValidLetters = false;
        
        for (int i = 0; i < processed.length(); ++i) {
            char letter = processed[i];
            juce::String letterMorse = "";
            
            switch (letter) {
                case 'a': letterMorse = ".-"; break;
                case 'b': letterMorse = "-..."; break;
                case 'c': letterMorse = "-.-."; break;
                case 'd': letterMorse = "-.."; break;
                case 'e': letterMorse = "."; break;
                case 'f': letterMorse = "..-."; break;
                case 'g': letterMorse = "--."; break;
                case 'h': letterMorse = "...."; break;
                case 'i': letterMorse = ".."; break;
                case 'j': letterMorse = ".---"; break;
                case 'k': letterMorse = "-.-"; break;
                case 'l': letterMorse = ".-.."; break;
                case 'm': letterMorse = "--"; break;
                case 'n': letterMorse = "-."; break;
                case 'o': letterMorse = "---"; break;
                case 'p': letterMorse = ".--."; break;
                case 'q': letterMorse = "--.-"; break;
                case 'r': letterMorse = ".-."; break;
                case 's': letterMorse = "..."; break;
                case 't': letterMorse = "-"; break;
                case 'u': letterMorse = "..-"; break;
                case 'v': letterMorse = "...-"; break;
                case 'w': letterMorse = ".--"; break;
                case 'x': letterMorse = "-..-"; break;
                case 'y': letterMorse = "-.--"; break;
                case 'z': letterMorse = "--.."; break;
                default: 
                    // Keep non-letters as-is (for direct morse like '.-')
                    letterMorse = juce::String::charToString(letter);
                    break;
            }
            
            if (letterMorse != juce::String::charToString(letter)) {
                hasValidLetters = true;
            }
            
            morseCode += letterMorse;
        }
        
        // Only use converted morse if we found valid letters
        if (hasValidLetters) {
            processed = morseCode;
        }
    }
    
    // Convert morse to pattern with custom durations (. = short, - = long, space = rest)
    for (int i = 0; i < processed.length(); ++i)
    {
        char c = processed[i];
        if (c == '.')
        {
            // Short duration: onset followed by (shortDuration-1) rests
            pattern.push_back(true);   // Onset
            for (int j = 1; j < shortDuration; ++j) {
                pattern.push_back(false);  // Rest
            }
        }
        else if (c == '-')
        {
            // Long duration: onset followed by (longDuration-1) rests
            pattern.push_back(true);   // Onset
            for (int j = 1; j < longDuration; ++j) {
                pattern.push_back(false);  // Rest
            }
        }
        else if (c == ' ')
        {
            pattern.push_back(false);  // Rest
        }
    }
    
    return pattern;
}

/**
 * MORSE LETTER ACCENT PATTERNS
 * 
 * Generates Morse code patterns with automatic accent placement at letter or word boundaries.
 * This enables rhythmic emphasis that follows the structure of Morse communication.
 * 
 * Formats:
 * - M:SOS{l}     - Standard Morse with letter accents (1:2 dot:dash ratio)
 * - M:HELP{w}    - Standard Morse with word accents (space-separated words)  
 * - L:1,3 AL{l}  - Custom durations with letter accents
 * - L:2,4 SOS{w} - Custom durations with word accents
 * 
 * Letter Boundary Rules:
 * - Each letter gets an accent at its first onset
 * - Inter-letter spacing: 3 units (traditional Morse standard)
 * - Letters converted: A=.-, B=-..., S=..., O=---, etc.
 * 
 * Word Boundary Rules:
 * - Each word gets an accent at its first onset
 * - Inter-word spacing: 7 units (traditional Morse standard)
 * - Words separated by spaces in input: "AB CD" = 2 words
 * 
 * Examples:
 * - M:SOS{l} → Pattern: ...---..., Accents: 100100100 (S, O, S letter starts)
 * - M:AB CD{w} → Accents mark start of "AB" and "CD" words
 * - L:1,3 AL{l} → Custom 1:3 durations with accents at A and L starts
 * 
 * @param morseStr Input string (letters, morse symbols, or M:/L: prefixed)
 * @param accentMode 'l' = letter accents, 'w' = word accents
 * @param shortDuration Steps for dots (default 1)
 * @param longDuration Steps for dashes (default 2)
 * @return Pair of (rhythm pattern, accent pattern)
 */
std::pair<std::vector<bool>, std::vector<bool>> UPIParser::parseMorseWithAccents(const juce::String& morseStr, char accentMode, int shortDuration, int longDuration)
{
    std::vector<bool> pattern;
    std::vector<bool> accents;
    
    // Process input: convert letters to morse if needed
    juce::String processed = morseStr.toLowerCase();
    std::vector<int> letterStartPositions; // Pattern positions where letters start
    std::vector<int> wordStartPositions;   // Pattern positions where words start
    
    if (processed.containsAnyOf("abcdefghijklmnopqrstuvwxyz"))
    {
        // Split into words first (space-separated)
        auto words = juce::StringArray::fromTokens(processed, " ", "");
        
        for (int wordIndex = 0; wordIndex < words.size(); ++wordIndex)
        {
            juce::String word = words[wordIndex];
            
            // Mark word start position
            wordStartPositions.push_back(static_cast<int>(pattern.size()));
            
            // Process each letter in the word
            for (int letterIndex = 0; letterIndex < word.length(); ++letterIndex)
            {
                char letter = word[letterIndex];
                
                // Mark letter start position
                letterStartPositions.push_back(static_cast<int>(pattern.size()));
                
                // Convert letter to morse and generate pattern directly
                juce::String letterMorse = "";
                switch (letter) {
                    case 'a': letterMorse = ".-"; break;
                    case 'b': letterMorse = "-..."; break;
                    case 'c': letterMorse = "-.-."; break;
                    case 'd': letterMorse = "-.."; break;
                    case 'e': letterMorse = "."; break;
                    case 'f': letterMorse = "..-."; break;
                    case 'g': letterMorse = "--."; break;
                    case 'h': letterMorse = "...."; break;
                    case 'i': letterMorse = ".."; break;
                    case 'j': letterMorse = ".---"; break;
                    case 'k': letterMorse = "-.-"; break;
                    case 'l': letterMorse = ".-.."; break;
                    case 'm': letterMorse = "--"; break;
                    case 'n': letterMorse = "-."; break;
                    case 'o': letterMorse = "---"; break;
                    case 'p': letterMorse = ".--."; break;
                    case 'q': letterMorse = "--.-"; break;
                    case 'r': letterMorse = ".-."; break;
                    case 's': letterMorse = "..."; break;
                    case 't': letterMorse = "-"; break;
                    case 'u': letterMorse = "..-"; break;
                    case 'v': letterMorse = "...-"; break;
                    case 'w': letterMorse = ".--"; break;
                    case 'x': letterMorse = "-..-"; break;
                    case 'y': letterMorse = "-.--"; break;
                    case 'z': letterMorse = "--.."; break;
                    default: 
                        // Keep non-letters as-is (for direct morse like '.-')
                        letterMorse = juce::String::charToString(letter);
                        break;
                }
                
                // Convert morse symbols directly to pattern
                for (int i = 0; i < letterMorse.length(); ++i)
                {
                    char c = letterMorse[i];
                    if (c == '.')
                    {
                        // Short duration: onset followed by (shortDuration-1) rests
                        pattern.push_back(true);   // Onset
                        for (int j = 1; j < shortDuration; ++j) {
                            pattern.push_back(false);  // Rest
                        }
                    }
                    else if (c == '-')
                    {
                        // Long duration: onset followed by (longDuration-1) rests
                        pattern.push_back(true);   // Onset
                        for (int j = 1; j < longDuration; ++j) {
                            pattern.push_back(false);  // Rest
                        }
                    }
                }
            }
        }
    }
    else
    {
        // Direct morse pattern like ".- ---" - treat each space-separated group as a letter
        auto groups = juce::StringArray::fromTokens(processed, " ", "");
        
        // If no spaces, treat entire string as one letter
        if (groups.size() == 0) {
            groups.add(processed);
        }
        
        for (int groupIndex = 0; groupIndex < groups.size(); ++groupIndex)
        {
            juce::String morseGroup = groups[groupIndex];
            
            // Mark both letter and word start (for direct morse, they're the same)
            letterStartPositions.push_back(static_cast<int>(pattern.size()));
            if (groupIndex == 0 || accentMode == 'w') {
                wordStartPositions.push_back(static_cast<int>(pattern.size()));
            }
            
            // Convert morse symbols directly to pattern
            for (int i = 0; i < morseGroup.length(); ++i)
            {
                char c = morseGroup[i];
                if (c == '.')
                {
                    // Short duration: onset followed by (shortDuration-1) rests
                    pattern.push_back(true);   // Onset
                    for (int j = 1; j < shortDuration; ++j) {
                        pattern.push_back(false);  // Rest
                    }
                }
                else if (c == '-')
                {
                    // Long duration: onset followed by (longDuration-1) rests
                    pattern.push_back(true);   // Onset
                    for (int j = 1; j < longDuration; ++j) {
                        pattern.push_back(false);  // Rest
                    }
                }
            }
        }
    }
    
    // Generate accent pattern based on onset indices (not pattern positions!)
    // The accent system operates on onset numbering, so we need to map
    // letter/word boundaries to onset indices rather than pattern positions
    
    // First, collect all onset positions in the pattern
    std::vector<int> onsetPositions;
    for (int i = 0; i < pattern.size(); ++i)
    {
        if (pattern[i])
        {
            onsetPositions.push_back(i);
        }
    }
    
    // Create accent pattern sized to number of onsets
    accents.resize(onsetPositions.size(), false);
    
    if (accentMode == 'l')
    {
        // Letter accents: find which onset index corresponds to each letter start
        for (int letterStartPos : letterStartPositions)
        {
            // Find the onset index for this pattern position
            for (int onsetIdx = 0; onsetIdx < onsetPositions.size(); ++onsetIdx)
            {
                if (onsetPositions[onsetIdx] == letterStartPos)
                {
                    accents[onsetIdx] = true;
                    break;
                }
            }
        }
    }
    else if (accentMode == 'w')
    {
        // Word accents: find which onset index corresponds to each word start
        for (int wordStartPos : wordStartPositions)
        {
            // Find the onset index for this pattern position
            for (int onsetIdx = 0; onsetIdx < onsetPositions.size(); ++onsetIdx)
            {
                if (onsetPositions[onsetIdx] == wordStartPos)
                {
                    accents[onsetIdx] = true;
                    break;
                }
            }
        }
    }
    
    return std::make_pair(pattern, accents);
}

//==============================================================================
// Pattern transformations and utilities moved to PatternUtils namespace

//==============================================================================
// Table-driven pattern recognition

// Custom validators for complex patterns
static bool validateBinaryPattern(const juce::String& input)
{
    juce::String processed = input.startsWith("b") ? input.substring(1) : input;
    if (processed.contains(":"))
        processed = processed.upToFirstOccurrenceOf(":", false, false);
    return processed.containsOnly("01");
}

static bool validateMorsePattern(const juce::String& input)
{
    // Check for accent suffix patterns: {l} or {w}
    juce::String cleaned = input;
    if (input.endsWith("{l}") || input.endsWith("{w}"))
    {
        cleaned = input.substring(0, input.length() - 3);
    }

    // Generator notation like B(3,8) / W(3,8) / D(3,8) uses parentheses, and
    // B/W/D/E/… are also Morse letters — without this guard the (greedy) Morse
    // matcher swallows them before isBarlowPattern() etc. Real Morse is
    // dots/dashes/letters/digits/spaces; it never contains parentheses.
    if (cleaned.containsAnyOf("()")) return false;

    bool result = cleaned.startsWith("m:") || cleaned.startsWith("l:") || cleaned.startsWith("d:")
                  || cleaned.containsOnly(".-") ||
                  cleaned.containsAnyOf("abcdefghijklmnopqrstuvwxyz");
    
    
    return result;
}

const std::map<UPIParser::PatternType, UPIParser::PatternRecognitionRule>& UPIParser::getPatternRules()
{
    static const std::map<PatternType, PatternRecognitionRule> rules = {
        {PatternType::Euclidean, {"E(", ")", "e("}},
        {PatternType::Polygon,   {"P(", ")", "p("}},
        {PatternType::Random,    {"R(", ")", "r("}},
        {PatternType::Barlow,    {"B(", ")", "b("}},
        {PatternType::Wolrab,    {"W(", ")", "w("}},
        {PatternType::Dilcue,    {"D(", ")", "d("}},
        {PatternType::Array,     {"[", "]"}},
        {PatternType::Binary,    {"", "", "", validateBinaryPattern}},
        {PatternType::Hex,       {"0x", ""}},
        {PatternType::Decimal,   {"d", ""}},
        {PatternType::Octal,     {"o", ""}},
        {PatternType::Morse,     {"", "", "", validateMorsePattern}}
    };
    return rules;
}

bool UPIParser::isPatternType(const juce::String& input, PatternType type)
{
    const auto& rules = getPatternRules();
    auto it = rules.find(type);
    if (it == rules.end()) return false;
    
    const auto& rule = it->second;
    
    // Use custom validator if provided
    if (rule.customValidator) {
        return rule.customValidator(input);
    }
    
    // Check primary prefix and suffix
    bool matchesStart = rule.startPrefix.isEmpty() || input.startsWith(rule.startPrefix);
    if (!matchesStart && !rule.alternateStart.isEmpty()) {
        matchesStart = input.startsWith(rule.alternateStart);
    }
    
    bool matchesEnd = rule.endSuffix.isEmpty() || input.endsWith(rule.endSuffix);
    
    // Special handling for Euclidean patterns (supports @# suffixes)
    if (type == PatternType::Euclidean && matchesStart) {
        return input.endsWith(")") || input.contains(")@") || input.contains(")#");
    }
    
    // Special handling for Array patterns (supports explicit step count with colon)
    if (type == PatternType::Array && matchesStart) {
        return input.endsWith("]") || input.contains("]:");
    }
    
    return matchesStart && matchesEnd;
}

//==============================================================================
// Legacy pattern recognition helpers (for backward compatibility)

bool UPIParser::isEuclideanPattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Euclidean);
}

bool UPIParser::isPolygonPattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Polygon);
}

bool UPIParser::isBinaryPattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Binary);
}

bool UPIParser::isArrayPattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Array);
}

bool UPIParser::isRandomPattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Random);
}

bool UPIParser::isBarlowPattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Barlow);
}

bool UPIParser::isWolrabPattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Wolrab);
}

bool UPIParser::isDilcuePattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Dilcue);
}

bool UPIParser::isHexPattern(const juce::String& input)
{
    // For hex patterns, we still need the detailed validation
    static const NumericPatternInfo hexInfo = {"0x", NumericBase::Hexadecimal, "0123456789ABCDEFabcdef"};
    return isNumericPattern(input, hexInfo);
}

bool UPIParser::isDecimalPattern(const juce::String& input)
{
    // For decimal patterns, we still need the detailed validation
    static const NumericPatternInfo decimalInfo = {"d", NumericBase::Decimal, "0123456789"};
    return isNumericPattern(input, decimalInfo);
}

bool UPIParser::isOctalPattern(const juce::String& input)
{
    // Check for both "0o" and "o" prefixes for octal patterns
    static const NumericPatternInfo octalInfo1 = {"0o", NumericBase::Octal, "01234567"};
    static const NumericPatternInfo octalInfo2 = {"o", NumericBase::Octal, "01234567"};
    return isNumericPattern(input, octalInfo1) || isNumericPattern(input, octalInfo2);
}

bool UPIParser::isMorsePattern(const juce::String& input)
{
    return isPatternType(input, PatternType::Morse);
}

//==============================================================================
// String processing utilities

/** Strip a trailing `PD(depth[, seed])`. depth accepts "20%" or "0.2". */
juce::String UPIParser::extractMicrotiming(const juce::String& input, ParseResult& result)
{
    const int open = input.lastIndexOfIgnoreCase("PD(");
    if (open < 0 || ! input.trim().endsWith(")")) return input;
    const int close = input.indexOf(open, ")");
    if (close < 0) return input;

    juce::String body = input.substring(open + 3, close).trim();
    juce::StringArray parts;
    parts.addTokens(body, ",", "");
    if (parts.size() < 1 || parts.size() > 2) return input;

    juce::String depthTok = parts[0].trim();
    const bool pct = depthTok.endsWith("%");
    if (pct) depthTok = depthTok.dropLastCharacters(1);
    if (depthTok.isEmpty() || ! depthTok.containsOnly("0123456789.")) return input;

    double depth = depthTok.getDoubleValue();
    if (pct) depth /= 100.0;
    result.hasMicrotiming = true;
    result.microtimingDepth = juce::jlimit(0.0, 1.0, depth);
    result.microtimingSeed = (parts.size() == 2) ? parts[1].trim().getIntValue() : 1;
    return input.substring(0, open).trim();
}

/** Strip a trailing `LS(ratio)` / `LS(min..max[, depth])`. A range with no
    explicit depth means FULL depth — otherwise it would silently do nothing. */
juce::String UPIParser::extractLongShort(const juce::String& input, ParseResult& result)
{
    const int open = input.lastIndexOfIgnoreCase("LS(");
    if (open < 0 || ! input.trim().endsWith(")")) return input;
    const int close = input.indexOf(open, ")");
    if (close < 0) return input;

    juce::String body = input.substring(open + 3, close).trim();
    juce::StringArray parts;
    parts.addTokens(body, ",", "");
    if (parts.size() < 1 || parts.size() > 2) return input;

    juce::String range = parts[0].trim();
    double lo = 0.0, hi = 0.0;
    const int dots = range.indexOf("..");
    if (dots >= 0)
    {
        lo = range.substring(0, dots).trim().getDoubleValue();
        hi = range.substring(dots + 2).trim().getDoubleValue();
    }
    else
    {
        lo = hi = range.getDoubleValue();
    }
    if (lo <= 0.0 && hi <= 0.0) return input;

    double depth;
    if (parts.size() == 2)
    {
        juce::String d = parts[1].trim();
        const bool pct = d.endsWith("%");
        if (pct) d = d.dropLastCharacters(1);
        depth = d.getDoubleValue();
        if (pct) depth /= 100.0;
    }
    else
    {
        depth = (hi > lo) ? 1.0 : 0.0;
    }

    result.hasLongShort = true;
    result.longShortMin = juce::jmax(1.0, lo);
    result.longShortMax = juce::jmax(result.longShortMin, hi);
    result.longShortDepth = juce::jlimit(0.0, 1.0, depth);
    return input.substring(0, open).trim();
}

juce::String UPIParser::cleanInput(const juce::String& input)
{
    return input.trim().toLowerCase();
}

juce::StringArray UPIParser::tokenize(const juce::String& input, const juce::String& delimiter)
{
    juce::StringArray tokens;
    tokens.addTokens(input, delimiter, "");
    return tokens;
}

bool UPIParser::hasTransformationPrefix(const juce::String& input)
{
    return input.startsWith("~") || input.startsWith("inv ") || 
           input.startsWith("rev ") || input.startsWith("comp ");
}

//==============================================================================
// Generic numeric pattern handler

bool UPIParser::isNumericPattern(const juce::String& input, const NumericPatternInfo& info)
{
    if (!input.startsWith(info.prefix))
        return false;
    
    juce::String content = input.substring(info.prefix.length());

    // Handle step count specification (e.g., "0xFF:16")
    if (content.contains(":"))
        content = content.upToFirstOccurrenceOf(":", false, false);

    // The digits are not optional. juce::String::containsOnly returns true for
    // an empty string, so without this the decimal prefix "d" swallowed
    // "d:2,3 ...-" whole: content became "" (everything after the FIRST colon
    // is read as a step count), the value parsed as decimal 0, and the
    // long/short Morse pattern came back as two silent steps named "d:2".
    // That is why `D:s,l` misbehaved while the identical `L:s,l` was fine —
    // "l" is not a numeric prefix, so nothing intercepted it.
    if (content.isEmpty())
        return false;

    return content.containsOnly(info.validChars);
}

UPIParser::ParseResult UPIParser::parseNumericPattern(const juce::String& input, const NumericPatternInfo& info, int stepCount)
{
    juce::String content = input.substring(info.prefix.length());
    int explicitSteps = stepCount;
    
    // Extract step count if specified
    if (content.contains(":"))
    {
        juce::String stepStr = content.fromFirstOccurrenceOf(":", false, false);
        explicitSteps = stepStr.getIntValue();
        content = content.upToFirstOccurrenceOf(":", false, false);
    }
    
    // Convert to decimal based on base (64-bit so patterns up to 64 steps round-
    // trip; e.g. progressive lengthening grows past the 32-bit int limit).
    uint64_t decimal = 0;
    switch (info.base)
    {
        case NumericBase::Binary:
            // Leftmost = LSB: the first character is bit 0, so the typed binary
            // string maps to itself once parseDecimal (also LSB) expands it.
            for (int i = 0; i < content.length(); ++i)
                if (content[i] == '1')
                    decimal |= (1ULL << i);
            break;
            
        case NumericBase::Octal:
            // Little-endian digits (leftmost = first step's triplet, low-order):
            // process RIGHT to LEFT so the rightmost digit is most significant.
            decimal = 0;

            for (int i = content.length() - 1; i >= 0; --i)
            {
                int octalDigit = content[i] - '0';
                decimal = (decimal << 3) | octalDigit;
            }
            break;
            
        case NumericBase::Decimal:
            decimal = content.getIntValue();
            break;
            
        case NumericBase::Hexadecimal:
            // Little-endian digits (leftmost = first step's nibble, low-order):
            // process RIGHT to LEFT so the rightmost digit is most significant.
            // So 0x94:8 = 10010010 (tresillo), 0x1:4 = 1000, 0x11:8 = 10001000.
            decimal = 0;

            for (int i = content.length() - 1; i >= 0; --i)
            {
                int hexDigit;
                if (content[i] >= '0' && content[i] <= '9')
                    hexDigit = content[i] - '0';
                else if (content[i] >= 'A' && content[i] <= 'F')
                    hexDigit = content[i] - 'A' + 10;
                else if (content[i] >= 'a' && content[i] <= 'f')
                    hexDigit = content[i] - 'a' + 10;
                else
                    continue;

                decimal = (decimal << 4) | hexDigit;
            }
            break;
    }
    
    // Calculate appropriate step count
    if (explicitSteps <= 0)
    {
        // The width is what the notation WROTE: one step per binary digit,
        // three per octal digit, four per hex digit. Not the bit-width of the
        // value — digits are packed little-endian, so `o10` and `0x10` have
        // value 1 while stating six and eight steps, and their trailing zero
        // digit is real (high steps that are empty). Only bare decimal, which
        // has no digit width, is sized from the value.
        //
        // There is no 8-step floor. That was added back when everything in
        // sight was an 8-step pattern; `:N` is how you ask for a length, and a
        // notation that yields 3 steps should give 3 steps.
        switch (info.base)
        {
            case NumericBase::Binary:      explicitSteps = content.length();     break;
            case NumericBase::Octal:       explicitSteps = content.length() * 3; break;
            case NumericBase::Hexadecimal: explicitSteps = content.length() * 4; break;
            case NumericBase::Decimal:
            default:
                explicitSteps = decimal > 0 ? static_cast<int>(std::ceil(std::log2(decimal + 1))) : 1;
                break;
        }
    }
    
    auto pattern = parseDecimal(decimal, explicitSteps);
    return createSuccess(pattern, info.prefix + content + ":" + juce::String(explicitSteps));
}

//==============================================================================
// Polygon combination helper

UPIParser::ParseResult UPIParser::parsePolygonForCombination(const juce::String& polygonStr, int targetSteps)
{
    // Parse P(sides,offset) or P(sides,offset,steps) but project onto targetSteps
    std::regex polygonRegex(R"([Pp]\((\d+),(\d+)(?:,(\d+))?\))");
    std::smatch match;
    std::string inputStr = polygonStr.toStdString();
    
    if (std::regex_search(inputStr, match, polygonRegex))
    {
        int sides = std::stoi(match[1].str());
        int offset = std::stoi(match[2].str());
        // Ignore the optional third parameter - we're projecting onto targetSteps
        
        auto pattern = parsePolygon(sides, offset, targetSteps);
        return createSuccess(pattern, "P(" + juce::String(sides) + "," + juce::String(offset) + "->" + juce::String(targetSteps) + ")");
    }
    
    return createError("Invalid polygon pattern: " + polygonStr);
}

// Progressive transformation state used to live HERE, as three file-scope
// statics — one map per process, keyed by pattern text. That is F1: every
// instance in a DAW shared them, a new project inherited the last one's
// leftovers, and the project file could not reach the copy that mattered.
// It now lives in ProgressiveTransformState, owned by the caller and passed in.
// See ProgressiveTransformState.h for the measurements that settled it.
/**
 * Applies progressive transformation to a base pattern, stepping through onset counts.
 * 
 * This function implements the core progressive transformation logic for the ">" syntax.
 * It maintains state between calls to create smooth transitions from base pattern to target.
 * 
 * Design Decisions:
 * - Uses pattern + transformer + target as unique key for state management
 * - Loops back to base pattern when target is reached (continuous cycling)
 * - Increments step counter AFTER pattern generation for UI consistency
 * - Implements LRU cleanup to prevent unbounded memory growth
 * 
 * @param basePattern   The starting pattern for transformation
 * @param transformerType  'e'=Euclidean, 'b'=Barlow, 'w'=Wolrab, 'd'=Dilcue
 * @param targetOnsets  Target number of onsets to progress toward
 * @return Next pattern in the progressive sequence
 */
std::vector<bool> UPIParser::applyProgressiveTransformation(const std::vector<bool>& basePattern, char transformerType, int targetOnsets, ProgressiveTransformState& progressive)
{
    // Create a unique key for this progressive pattern
    // Key format: "basePattern + transformerType + targetOnsets"
    // Example: "10000000e8" for E(1,8)E>8
    juce::String patternKey = PatternUtils::patternToBinary(basePattern) + juce::String(transformerType) + juce::String(targetOnsets);
    
    
    // Check if cleanup is needed before proceeding
    // Prevents unbounded growth of progressive state maps
    progressive.evictIfNeeded();
    
    // Track access for LRU cleanup
    // More frequently accessed patterns are kept longer
    progressive.accessCount[patternKey]++;
    
    // Initialize or get the current pattern state
    std::vector<bool> currentPattern;
    
    if (progressive.patterns.find(patternKey) == progressive.patterns.end())
    {
        // First time - return base pattern directly without transformation
        // This ensures the user sees the starting pattern on initial trigger
        progressive.patterns[patternKey] = basePattern;
        progressive.stepCount[patternKey] = 1; // UI shows step 1 for base pattern
        return basePattern;
    }
    else
    {
        // Get the current state from previous transformation
        // This continues the progressive sequence from where it left off
        currentPattern = progressive.patterns[patternKey];
    }
    
    int currentOnsets = PatternUtils::countOnsets(currentPattern);
    
    // Check if we've reached the target - if so, loop back to base pattern
    // This creates continuous cycling behavior for live performance
    if (currentOnsets == targetOnsets)
    {
        progressive.patterns[patternKey] = basePattern;
        progressive.stepCount[patternKey] = 1; // Reset UI to step 1
        return basePattern;
    }
    
    // Calculate the next step in the progression
    // Direction: +1 for concentration (adding onsets), -1 for dilution (removing onsets)
    int direction = (targetOnsets > currentOnsets) ? 1 : -1;
    int nextOnsets = currentOnsets + direction;
    
    
    // Clamp to valid range to prevent overshooting the target
    // This ensures we don't go beyond the target onset count
    if (direction > 0)
    {
        nextOnsets = std::min(nextOnsets, targetOnsets);
    }
    else
    {
        nextOnsets = std::max(nextOnsets, targetOnsets);
    }
    
    
    // Transform from current pattern to next step
    // Each transformer type uses different algorithms for onset placement/removal
    std::vector<bool> result;
    
    switch (transformerType)
    {
        case 'b': // Barlow transformation
        {
            // Uses indispensability theory for musically intelligent onset placement
            // Higher indispensability = more likely to have onsets
            result = PatternUtils::generateBarlowTransformation(currentPattern, nextOnsets, false);
            break;
        }
        case 'w': // Wolrab (anti-Barlow) transformation
        {
            // Inverts Barlow logic: lower indispensability = more likely to have onsets
            // Creates anti-metrical, groove-oriented patterns
            result = PatternUtils::generateBarlowTransformation(currentPattern, nextOnsets, true);
            break;
        }
        case 'e': // Euclidean transformation
        {
            // Uses Euclidean algorithm for even distribution
            // Maintains rhythmic regularity during transformation
            result = PatternUtils::generateEuclideanTransformation(currentPattern, nextOnsets, false);
            break;
        }
        case 'd': // Dilcue (anti-Euclidean) transformation
        {
            // Inverts Euclidean logic for more irregular patterns
            // Creates syncopated, unexpected rhythmic structures
            result = PatternUtils::generateEuclideanTransformation(currentPattern, nextOnsets, true);
            break;
        }
        default:
        {
            // Fallback: return current pattern unchanged
            result = currentPattern;
            break;
        }
    }
    
    // Store the result for the next step 
    // This becomes the current pattern for the next transformation call
    progressive.patterns[patternKey] = result;
    
    // Increment step counter to reflect what we're about to return
    // This ensures the UI shows the correct step number (1-based)
    // Step 1 = base pattern, Step 2 = first transformation, etc.
    progressive.stepCount[patternKey]++;
    
    
    return result;
}

// resetProgressiveState / resetAllProgressiveStates / getProgressiveStepCount
// are now ProgressiveTransformState::forget / clear / stepCountFor, called on
// the state the caller owns.

//==============================================================================
// Error handling

UPIParser::ParseResult UPIParser::createError(const juce::String& message)
{
    ParseResult result;
    result.type = ParseResult::Error;
    result.errorMessage = message;
    return result;
}

UPIParser::ParseResult UPIParser::createSuccess(const std::vector<bool>& pattern, const juce::String& name)
{
    ParseResult result;
    result.type = ParseResult::Single;
    result.pattern = pattern;
    result.patternName = name;
    result.stepCount = static_cast<int>(pattern.size());
    return result;
}


//==============================================================================
std::vector<bool> UPIParser::parseAccentPattern(const juce::String& accentStr)
{
    juce::String trimmed = accentStr.trim();
    
    
    if (trimmed.isEmpty())
        return {};
    
    // Handle rotation in accent patterns: E(1,3)@-2
    if (trimmed.contains("@"))
    {
        auto parts = tokenize(trimmed, "@");
        if (parts.size() == 2)
        {
            auto basePattern = parseAccentPattern(parts[0].trim());
            int rotationSteps = parts[1].trim().getIntValue();
            if (!basePattern.empty())
            {
                // Negate rotation to make positive rotations go clockwise (webapp standard)
                auto result = PatternUtils::rotatePattern(basePattern, -rotationSteps);
                
                
                return result;
            }
        }
    }
    
    // Handle Euclidean accent patterns: E(3,8) or e(3,8)
    if ((trimmed.startsWith("E(") || trimmed.startsWith("e(")) && trimmed.endsWith(")"))
    {
        auto content = trimmed.substring(2, trimmed.length() - 1);
        auto parts = juce::StringArray::fromTokens(content, ",", "");
        
        if (parts.size() >= 2)
        {
            int onsets = parts[0].trim().getIntValue();
            int steps = parts[1].trim().getIntValue();
            auto result = parseEuclidean(onsets, steps);
            
            
            return result;
        }
    }
    
    // Handle Barlow accent patterns: B(3,8)
    if (trimmed.startsWith("B(") && trimmed.endsWith(")"))
    {
        auto content = trimmed.substring(2, trimmed.length() - 1);
        auto parts = juce::StringArray::fromTokens(content, ",", "");
        
        if (parts.size() >= 2)
        {
            int onsets = parts[0].trim().getIntValue();
            int steps = parts[1].trim().getIntValue();
            
            // Create base pattern with single onset and transform to target using Barlow
            std::vector<bool> basePattern(steps, false);
            basePattern[0] = true; // Start with downbeat
            
            return PatternUtils::generateBarlowTransformation(basePattern, onsets, false);
        }
    }
    
    // Handle array patterns: [0,2]:3
    if (trimmed.startsWith("[") && trimmed.contains("]"))
    {
        return parseArray(trimmed);
    }
    
    // Handle Morse code: .-- or .-. or L:1,3 .- or M:SOS{l} or SOS{w}
    if (trimmed.containsAnyOf(".-") || trimmed.containsAnyOf("abcdefghijklmnopqrstuvwxyz") || 
        trimmed.startsWith("m:")
        || ((trimmed.startsWith("l:") || trimmed.startsWith("d:")) && trimmed.contains(" ")))
    {
        // Check for accent suffix patterns: {l} or {w}
        char accentMode = 0;
        juce::String codeWithoutAccent = trimmed;
        
        if (trimmed.endsWith("{l}"))
        {
            accentMode = 'l';
            codeWithoutAccent = trimmed.substring(0, trimmed.length() - 3);
        }
        else if (trimmed.endsWith("{w}"))
        {
            accentMode = 'w';
            codeWithoutAccent = trimmed.substring(0, trimmed.length() - 3);
        }
        
        // Check for L: custom duration format first
        // `L:s,l` is this engine's spelling; `D:s,l` is the webapp's (and the
        // original Rhythm Pattern Explorer's documented "Custom Durations").
        // Both are accepted everywhere so a pattern written in one place plays
        // in the other — the divergence was silent and cost real confusion.
        if (codeWithoutAccent.startsWith("l:") || codeWithoutAccent.startsWith("d:"))
        {
            // Parse L:short,long / D:short,long pattern format
            juce::String params = codeWithoutAccent.substring(2).trim();
            int spacePos = params.indexOfChar(' ');
            if (spacePos > 0)
            {
                juce::String durationsStr = params.substring(0, spacePos);
                juce::String morseCode = params.substring(spacePos + 1).trim();
                
                // Parse short,long durations
                int commaPos = durationsStr.indexOfChar(',');
                if (commaPos > 0)
                {
                    int shortDuration = durationsStr.substring(0, commaPos).getIntValue();
                    int longDuration = durationsStr.substring(commaPos + 1).getIntValue();
                    
                    if (shortDuration > 0 && longDuration > 0)
                    {
                        if (accentMode != 0)
                        {
                            // L: with accents - return only the accent pattern
                            auto result = parseMorseWithAccents(morseCode, accentMode, shortDuration, longDuration);
                            return result.second; // Return only accent pattern
                        }
                        else
                        {
                            // L: without accents
                            return parseMorseWithDurations(morseCode, shortDuration, longDuration);
                        }
                    }
                }
            }
        }
        else
        {
            // M: prefix or direct morse/letters
            juce::String morseCode = codeWithoutAccent;
            if (codeWithoutAccent.startsWith("m:"))
            {
                morseCode = codeWithoutAccent.substring(2).trim();
            }
            
            if (accentMode != 0)
            {
                // M: with accents - return only the accent pattern
                auto result = parseMorseWithAccents(morseCode, accentMode);
                return result.second; // Return only accent pattern
            }
            else
            {
                // M: without accents or plain morse
                return parseMorse(morseCode);
            }
        }
    }
    
    // Handle hex patterns: 0x1A
    if (trimmed.startsWith("0x") || trimmed.startsWith("0X"))
    {
        auto hexPart = trimmed.substring(2);
        if (hexPart.containsOnly("0123456789ABCDEFabcdef"))
        {
            // Little-endian digits: reverse before the ordinary hex parse so the
            // first step's nibble (leftmost digit) is the low-order one.
            juce::String reversed;
            for (int i = hexPart.length() - 1; i >= 0; --i) reversed += hexPart[i];
            uint64_t decimal = static_cast<uint64_t>(reversed.getHexValue64());
            int bits = hexPart.length() * 4; // Each hex digit = 4 bits
            return parseDecimal(decimal, bits);
        }
    }
    
    // Handle binary string: 101010
    if (trimmed.containsOnly("01"))
    {
        return parseBinary(trimmed);
    }
    
    // Default: treat as binary string, convert invalid chars to 0
    std::vector<bool> pattern;
    for (int i = 0; i < trimmed.length(); ++i)
    {
        pattern.push_back(trimmed[i] == '1');
    }
    
    return pattern;
}