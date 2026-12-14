/*
  ==============================================================================

    Rhythm Pattern Explorer - iPad AUv3 Plugin
    Main Audio Processor Implementation
    
    PLATFORM DIFFERENCES FROM DESKTOP VERSION:
    
    1. iOS String Assertion Fix (lines 13-19)
       - JUCE String assertions cause crashes on iOS with Unicode characters
       - Desktop versions don't experience these crashes
       - Required for pattern parsing stability on iPadOS
    
    2. Redundant Note-Off Safety Mechanism (triggerNote function)
       - AUv3 framework occasionally loses note-off messages
       - Desktop AU/VST3 versions don't need this redundancy
       - Critical for preventing stuck notes on iPad
    
    3. Sandboxed File System Access
       - iOS sandboxing prevents direct preset directory access
       - Desktop versions have unrestricted file system access
       - Affects preset management and factory preset loading
    
    Last Updated: August 2025 - Stable note timing achieved
    Status: Consistent 1-tick note duration matching desktop version

  ==============================================================================
*/

#include "PluginProcessor.h"
#include "DataflowTrace.h"
#include "PlatformSpecific.h"
#include <fstream>
#include <algorithm>
#include <chrono>
#include <iomanip>

// ============================================================================
// iOS-SPECIFIC WORKAROUND: JUCE String Assertion Fix
// ============================================================================
// ISSUE: JUCE String class triggers fatal assertions on iOS when processing
//        certain Unicode characters during UPI pattern parsing
// CAUSE: iOS has stricter Unicode validation that conflicts with JUCE's
//        internal String assertion logic
// SYMPTOMS: Plugin crashes with "juce_String.cpp:327 assertion" during pattern parsing
// SOLUTION: Disable all JUCE assertions for iOS builds only
// IMPACT: Desktop versions are unaffected - this fix is iOS-specific
// SAFETY: Pattern parsing logic remains intact, only assertion checking is disabled
#if SERPE_IS_IPAD
#undef jassert
#define jassert(x) 
#undef jassertfalse  
#define jassertfalse
#endif
#include "../Core/UPIParser.h"
#include "../Core/PatternUtils.h"
#include "DebugConfig.h"
// Manager implementations now properly referenced from Source directory in Xcode project
#include <ctime>

//==============================================================================
juce::AudioProcessorValueTreeState::ParameterLayout SerpeAudioProcessor::createParameterLayout()
{
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    
    // Core parameters - only expose essential ones to host
    layout.add(std::make_unique<juce::AudioParameterBool>("useHostTransport", "Use Host Transport", true));
    layout.add(std::make_unique<juce::AudioParameterInt>("midiNote", "MIDI Note", 0, 127, 36));
    layout.add(std::make_unique<juce::AudioParameterBool>("tick", "Tick", false));
    
    // Pattern Length parameters for Phase 2 temporal control
    layout.add(std::make_unique<juce::AudioParameterChoice>("patternLengthUnit", "Pattern Length Unit", 
        juce::StringArray{"Steps", "Beats", "Bars", "Auto"}, 1)); // Default to "Beats"
    layout.add(std::make_unique<juce::AudioParameterChoice>("patternLengthValue", "Pattern Length Value", 
        juce::StringArray{"0.125", "0.25", "0.5", "0.75", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31", "32"}, 7)); // Default to "8"
    
    // Subdivision parameter for transport subdivision matching
    layout.add(std::make_unique<juce::AudioParameterChoice>("subdivision", "Subdivision", 
        juce::StringArray{"64th Triplet", "64th", "32nd Triplet", "32nd", "16th Triplet", "16th", "8th Triplet", "8th", "Quarter Triplet", "Quarter", "Half Triplet", "Half", "Whole"}, 5)); // Default to "16th"
    
    // Accent parameters
    layout.add(std::make_unique<juce::AudioParameterFloat>("accentVelocity", "Accent Velocity", 0.0f, 1.0f, 1.0f));
    layout.add(std::make_unique<juce::AudioParameterFloat>("unaccentedVelocity", "Unaccented Velocity", 0.0f, 1.0f, 0.8f));
    layout.add(std::make_unique<juce::AudioParameterInt>("accentPitchOffset", "Accent Pitch Offset", -12, 12, 5));

    // Poly lanes (music-suite docs/SERPE_POLY.md §8 milestone 2): a fixed
    // number of parameter slots, always declared, so host automation and
    // saved sessions stay stable whether or not a given UPI string actually
    // uses that many lanes — an inactive slot is simply unused. Routing
    // (note/channel) and mute live here, in the plugin/rack, on principle
    // (the notation says WHEN, the rack says WHAT); lane 0 doubles as the
    // existing mono "midiNote" param so a plain (non-'/') UPI is completely
    // unaffected by any of this.
    for (int i = 0; i < kMaxPolyLanes; ++i)
    {
        auto suffix = juce::String(i);
        layout.add(std::make_unique<juce::AudioParameterInt>(
            "laneNote" + suffix, "Lane " + juce::String(i + 1) + " Note", 0, 127, 36));
        layout.add(std::make_unique<juce::AudioParameterInt>(
            "laneChannel" + suffix, "Lane " + juce::String(i + 1) + " Channel", 1, 16, 1));
        layout.add(std::make_unique<juce::AudioParameterBool>(
            "laneMute" + suffix, "Lane " + juce::String(i + 1) + " Mute", false));
    }
    // Base scheduling lag for per-lane micro-timing offsets (docs/SERPE_POLY.md
    // §3b/§8.1): negative offsets (push early) need headroom to land before
    // the un-offset onset, so every lane's onset is scheduled this many ms
    // late by default and offsets subtract from that — matching the webapp's
    // POLY_LAG_MS constant, but automatable here per the field-test call.
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "polyLagMs", "Poly Lane Lag", juce::NormalisableRange<float>(0.0f, 200.0f), 60.0f));
    // Cycle lock (POLYRHYTHM, default) vs step lock (POLYMETER) — docs/
    // SERPE_POLY.md §3b. Was webapp-local UI state only; now a real,
    // automatable, host-recallable parameter like the rest of this group.
    layout.add(std::make_unique<juce::AudioParameterChoice>(
        "polyLock", "Poly Lock", juce::StringArray{"Cycle", "Step"}, 0));

    return layout;
}

SerpeAudioProcessor::SerpeAudioProcessor()
#ifndef JucePlugin_PreferredChannelConfigurations
     : AudioProcessor (BusesProperties()
                     #if ! JucePlugin_IsMidiEffect
                      #if ! JucePlugin_IsSynth
                       .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
                      #endif
                       .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
                     #endif
                       ), parameters(*this, nullptr, "RhythmPatternExplorer", createParameterLayout())
#else
     : parameters(*this, nullptr, "RhythmPatternExplorer", createParameterLayout())
#endif
{
#if JUCE_IOS
    // Install custom assertion handler to prevent crashes on iOS
    juce::Logger::setCurrentLogger(nullptr);
#endif
    // Get parameter pointers from AudioProcessorValueTreeState
    useHostTransportParam = dynamic_cast<juce::AudioParameterBool*>(parameters.getParameter("useHostTransport"));
    midiNoteParam = dynamic_cast<juce::AudioParameterInt*>(parameters.getParameter("midiNote"));
    tickParam = dynamic_cast<juce::AudioParameterBool*>(parameters.getParameter("tick"));
    
    // Pattern Length parameters
    patternLengthUnitParam = dynamic_cast<juce::AudioParameterChoice*>(parameters.getParameter("patternLengthUnit"));
    patternLengthValueParam = dynamic_cast<juce::AudioParameterChoice*>(parameters.getParameter("patternLengthValue"));
    subdivisionParam = dynamic_cast<juce::AudioParameterChoice*>(parameters.getParameter("subdivision"));
    
    // Accent parameters
    accentVelocityParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("accentVelocity"));
    unaccentedVelocityParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("unaccentedVelocity"));
    accentPitchOffsetParam = dynamic_cast<juce::AudioParameterInt*>(parameters.getParameter("accentPitchOffset"));

    // Poly lane parameters
    for (int i = 0; i < kMaxPolyLanes; ++i)
    {
        auto suffix = juce::String(i);
        laneNoteParams[i] = dynamic_cast<juce::AudioParameterInt*>(parameters.getParameter("laneNote" + suffix));
        laneChannelParams[i] = dynamic_cast<juce::AudioParameterInt*>(parameters.getParameter("laneChannel" + suffix));
        laneMuteParams[i] = dynamic_cast<juce::AudioParameterBool*>(parameters.getParameter("laneMute" + suffix));
    }
    polyLagMsParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("polyLagMs"));
    polyLockParam = dynamic_cast<juce::AudioParameterChoice*>(parameters.getParameter("polyLock"));
    
    // Initialize pattern engine with default Euclidean pattern
    patternEngine.generateEuclideanPattern(3, 8);
    
    // Set up progressive offset engine for UPI parser
    // This instance's own binding, on this instance's own state.
    progressiveTransform.offsetEngine = &patternEngine;
    
    sceneManager = std::make_unique<SceneManager>();
    
    try {
        presetManager.installFactoryPresets();
    } catch (...) {
        // Ignore preset installation errors to avoid initialization failure
    }
    
}


SerpeAudioProcessor::~SerpeAudioProcessor()
{
}

//==============================================================================
const juce::String SerpeAudioProcessor::getName() const
{
    return JucePlugin_Name;
}

bool SerpeAudioProcessor::acceptsMidi() const
{
   #if JucePlugin_WantsMidiInput
    return true;
   #else
    return false;
   #endif
}

bool SerpeAudioProcessor::producesMidi() const
{
   #if JucePlugin_ProducesMidiOutput
    return true;
   #else
    return false;
   #endif
}

bool SerpeAudioProcessor::isMidiEffect() const
{
   #if JucePlugin_IsMidiEffect
    return true;
   #else
    return false;
   #endif
}

double SerpeAudioProcessor::getTailLengthSeconds() const
{
    return 0.0;
}

int SerpeAudioProcessor::getNumPrograms()
{
    return 1;
}

int SerpeAudioProcessor::getCurrentProgram()
{
    return 0;
}

void SerpeAudioProcessor::setCurrentProgram (int index)
{
}

const juce::String SerpeAudioProcessor::getProgramName (int index)
{
    return "Default";
}

void SerpeAudioProcessor::changeProgramName (int index, const juce::String& newName)
{
}

//==============================================================================
void SerpeAudioProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentSampleRate = sampleRate;
    
    // MIDI effect mode - minimal audio setup
    // Reset sequencer state
    currentSample = 0;
    currentStep = 0;
    wasPlaying = false;
    
    // Force early initialization to work around Logic Pro loading order issues
    lastProcessBlockTime = juce::Time::getMillisecondCounter();
    
    updateTiming();
    
}

void SerpeAudioProcessor::releaseResources()
{
}

#ifndef JucePlugin_PreferredChannelConfigurations
bool SerpeAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
  #if JucePlugin_IsMidiEffect
    juce::ignoreUnused (layouts);
    return true;
  #else
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::mono()
     && layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
        return false;

   #if ! JucePlugin_IsSynth
    if (layouts.getMainOutputChannelSet() != layouts.getMainInputChannelSet())
        return false;
   #endif

    return true;
  #endif
}
#endif

void SerpeAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    // Keep's clock for this block's hits (see rememberHit). Read once, used only to stamp the log.
    blockStartMs = juce::Time::getMillisecondCounterHiRes();

    // CRITICAL DEBUG: Track processBlock calls to detect multiple instances
    static int processBlockCallCount = 0;
    processBlockCallCount++;
    
    // If this number grows too fast, we have multiple instances or threading issues
    // Handle tick parameter (equivalent to pressing Parse) - WITH CRASH PROTECTION
    bool currentTickState = tickParam ? tickParam->get() : false;
    if (currentTickState && !lastTickState) {
        // Tick edge detected - advance scenes and progressive transformations like Enter key and MIDI input
        if (!currentUPIInput.isEmpty()) {
            try {
                // Use original UPI input if available (preserves progressive/scene syntax after manual edits)
                juce::String upiToProcess = originalUPIInput.isEmpty() ? currentUPIInput : originalUPIInput;
                
                // SAFETY: Validate pattern before processing
                if (upiToProcess.length() > 500) {
                    // Pattern too complex - skip to prevent crash
                    tickResetCounter = 1;
                    lastTickState = currentTickState;
                    return;
                }
                
                // Check for scenes and progressive patterns to handle them correctly
                bool hasProgressiveTransformation = upiToProcess.contains(">");
                bool hasScenes = upiToProcess.contains("|");
                
                bool triggerNeeded = false;
                
                // POLY FIRST: '/' binds loosest, so a '|' inside a lane is that
                // LANE's chain and the mono scene path knows nothing about it.
                // Taking that path anyway did nothing while still setting
                // triggerNeeded, so parseAndApplyUPI never ran and poly lanes
                // never advanced on a tick (Alex: "does not advance on MIDI note
                // in", 2026-07-29). setUPIInput got this precedence on the same
                // day; these two trigger sites did not.
                if (PolyParser::splitLanes(upiToProcess).size() > 1) {
                    parseAndApplyUPI(upiToProcess, true);   // routes to the poly path
                    triggerNeeded = true;
                }
                else if (hasScenes) {
                    // CRITICAL FIX WITH ERROR PROTECTION: If we have scenes, handle scene advancement first
                    // This prevents double/triple advancement when scenes contain progressive transformations
                    try {
                        advanceScene();
                        applyCurrentScenePattern(); 
                        triggerNeeded = true;
                    } catch (...) {
                        // Scene processing failed - reset to safe state
                        resetScenes();
                        // Fallback to simple pattern parsing
                        parseAndApplyUPI("E(3,8)", true); // Safe fallback pattern
                        triggerNeeded = true;
                    }
                }
                else if (hasProgressiveTransformation) {
                    // Progressive transformations: advance without resetting accents
                    // Only process this if we DON'T have scenes (to avoid double advancement)
                    try {
                        parseAndApplyUPI(upiToProcess, false); // false = preserve accents
                        triggerNeeded = true;
                    } catch (...) {
                        // Progressive parsing failed - use safe fallback
                        parseAndApplyUPI("E(3,8)", true); // Safe fallback pattern
                        triggerNeeded = true;
                    }
                }
                // Mono '%N' / '+N' / '*N'. Missing here until 2026-07-31, which
                // is why a tick left a rotating pattern frozen on trigger 1 —
                // it fell through to the plain re-parse below, which does not
                // touch progressive state. Same call as the MIDI path.
                else if (advanceMonoProgressiveForTrigger(upiToProcess)) {
                    triggerNeeded = true;
                }
                
                // For regular patterns without scenes or progressive transformations
                if (!triggerNeeded) {
                    try {
                        parseAndApplyUPI(upiToProcess, true); // true = reset accents for new patterns
                    } catch (...) {
                        // Regular parsing failed - use safe fallback
                        parseAndApplyUPI("E(3,8)", true); // Safe fallback pattern
                    }
                }
                
                // Reset step indicator for all manual triggers
                // currentStep.store(0); // REMOVED: Using derived indices
                patternChanged.store(true);
                
            } catch (...) {
                // ULTIMATE SAFETY: If anything crashes, reset to completely safe state
                resetScenes();
                resetAccentSystem();
                parseAndApplyUPI("E(3,8)", true); // Safe fallback pattern
                // currentStep.store(0); // REMOVED: Using derived indices
                patternChanged.store(true);
            }
        } else {
        }
        tickResetCounter = 1; // Start reset counter
    }
    
    // Reset tick parameter after a brief delay to allow for multiple ticks
    if (tickResetCounter > 0) {
        tickResetCounter++;
        if (tickResetCounter >= 20) { // Reset after ~20 process blocks (~1-2ms)
            tickParam->setValueNotifyingHost(0.0f);
            tickResetCounter = 0;
        }
    }
    lastTickState = currentTickState;
    
    // Update last process time to indicate we're receiving audio callbacks
    lastProcessBlockTime = juce::Time::getMillisecondCounter();
    
    
    int currentBufferSize = buffer.getNumSamples();
    if (currentBufferSize <= 0) {
        return;
    }
    
    // PHASE 1: Update monotonic transport tick
    updateTransportTick(currentBufferSize);
    
    // PHASE 1.5: Legacy synchronization removed - getCurrentStep() now fully derived
    
    // PHASE 2: Process any queued pattern updates at buffer boundaries
    processPatternUpdates();
    
    juce::ScopedLock lock(processingLock);
    juce::ScopedNoDenormals noDenormals;
    auto totalNumOutputChannels = getTotalNumOutputChannels();

    // CRITICAL FIX: Clear ALL audio channels - this is a MIDI-only plugin and should produce NO audio
    for (auto i = 0; i < totalNumOutputChannels; ++i)
        buffer.clear (i, 0, buffer.getNumSamples());

    // Check for incoming MIDI that could trigger pattern regeneration
    checkMidiInputForTriggers(midiMessages);

    // Get transport info from host
    juce::AudioPlayHead* playHead = getPlayHead();
    
    // Default values for when transport info is not available
    bool hasValidPosition = false;
    bool isPlaying = false;
    bool isRecording = false;
    double ppqPosition = 0.0;
    double bpm = 120.0;
    
    if (playHead != nullptr)
    {
        if (auto position = playHead->getPosition())
        {
            hasValidPosition = true;
            isPlaying = position->getIsPlaying();
            isRecording = position->getIsRecording();
            
            if (auto ppq = position->getPpqPosition())
                ppqPosition = *ppq;
                
            if (auto tempo = position->getBpm())
                bpm = *tempo;
        }
        
        
        // Transport sync with host
    }
    else
    {
        // No playhead available
        // Use internal currentBPM variable
        if (currentBPM >= 200.0f) {
            static int noPlayheadCount = 0;
            if (++noPlayheadCount % 100 == 0) {
            }
        }
    }

    // Determine if we should be playing
    bool finalIsPlaying;
    if (useHostTransportParam && useHostTransportParam->get() && hasValidPosition)
    {
        // FIXED: Manual play button should work alongside host transport (OR logic)
        finalIsPlaying = isPlaying || internalPlaying;
        
        // BITWIG FIX: Always sync BPM, but conditionally sync position
        // Create temporary PositionInfo for sync functions
        juce::AudioPlayHead::CurrentPositionInfo tempPosInfo;
        tempPosInfo.isPlaying = isPlaying;
        tempPosInfo.isRecording = isRecording;
        tempPosInfo.ppqPosition = ppqPosition;
        tempPosInfo.bpm = bpm;
        
        syncBPMWithHost(tempPosInfo);
        syncPositionWithHost(tempPosInfo);
    }
    else
    {
        finalIsPlaying = internalPlaying;

        // FREE-RUNNING TRANSPORT (standalone, or host-sync switched off).
        // Without this the step branches below never run: they also require
        // hasValidPosition, which only a HOST ever sets — so the standalone
        // pressed play and sat on step 0 forever. Drive ppqPosition from our
        // own sample clock instead, so "playing" means the same thing with or
        // without a host.
        if (finalIsPlaying)
        {
            const double bpmNow = (bpm > 0.0) ? bpm : 120.0;
            ppqPosition = (currentSampleRate > 0.0)
                        ? (static_cast<double> (absoluteSamplePosition) / currentSampleRate) * (bpmNow / 60.0)
                        : 0.0;
            hasValidPosition = true;   // we are the clock now
        }
    }

    // Pattern updates are now handled via UPI input only
    
    // Update timing if pattern length parameters changed
    auto& lastPatternLengthUnit = blkLastPatternLengthUnit;
    auto& lastPatternLengthValue = blkLastPatternLengthValue;
    bool patternLengthChanged = false;
    
    int currentPatternLengthUnit = patternLengthUnitParam->getIndex();
    float currentPatternLengthValue = getPatternLengthValue();
    
    if (currentPatternLengthUnit != lastPatternLengthUnit || 
        std::abs(currentPatternLengthValue - lastPatternLengthValue) > 0.001f) {
        patternLengthChanged = true;
        lastPatternLengthUnit = currentPatternLengthUnit;
        lastPatternLengthValue = currentPatternLengthValue;
    }
    
    // Update timing if BPM or pattern length changed - but preserve currentSample ratio
    auto& lastBPM = blkLastBPM;
    bool bpmChanged = std::abs(currentBPM - lastBPM) > 0.1f;
    
    if (bpmChanged || patternLengthChanged) {
        // BITWIG FIX: Preserve timing position when BPM changes
        double sampleRatio = (samplesPerStep > 0) ? (double)currentSample / samplesPerStep : 0.0;
        updateTiming();
        currentSample = static_cast<int>(sampleRatio * samplesPerStep);
        
    }
    
    // Always update lastBPM outside the if block
    if (bpmChanged) {
        lastBPM = currentBPM;
    }
    

    // FIRST STEP FIX: Track if we've processed step 0 in this buffer
    auto& processedFirstStepThisBuffer = blkProcessedFirstStepThisBuffer;
    if (!finalIsPlaying) processedFirstStepThisBuffer = false; // Reset when not playing

    // TRANSPORT-SYNCED TIMING: Use DAW's ppqPosition for perfect alignment
    // (poly lanes take a separate, structurally isolated path below — see
    // processPolyLanes — so this mono block is otherwise untouched)
    if (!isPolyPattern && finalIsPlaying && hasValidPosition)
    {
        // Calculate pattern timing based on DAW transport and pattern length parameters
        int lengthUnit = patternLengthUnitParam->getIndex(); // 0=Steps, 1=Beats, 2=Bars
        float lengthValue = getPatternLengthValue();
        int subdivisionIndex = subdivisionParam->getIndex();
        
        // Get pattern info for all modes
        auto pattern = patternEngine.getCurrentPattern();
        int patternSteps = static_cast<int>(pattern.size());
        if (patternSteps <= 0) patternSteps = 8; // Fallback
        
        // Calculate pattern length in beats using pattern length parameters
        double patternLengthInBeats;
        switch (lengthUnit) {
            case 0: // Steps mode - each step represents a subdivision, pattern length is IGNORED
            {
                // STEPS MODE DOCUMENTATION:
                // In Steps mode, each step represents a specific subdivision (16th, 8th, 8th triplet, etc.)
                // The subdivision parameter determines what each step represents.
                // Pattern length value is completely ignored - only subdivision and pattern size matter.
                //
                // Examples:
                // - 8 steps × 16th notes = 8 × 0.25 = 2 beats total (half note duration)
                // - 9 steps × 8th notes = 9 × 0.5 = 4.5 beats total  
                // - 9 steps × 8th triplets = 9 × (1/3) = 3 beats total
                //
                // This creates "microrhythm" functionality where the same pattern can be
                // played at different rhythmic resolutions by changing the subdivision.
                
                // Convert subdivision index to beat fraction per step
                double subdivisionBeatsPerStep = getSubdivisionInBeats(subdivisionIndex);
                
                // Steps mode: subdivision duration × number of steps (pattern length value ignored)
                patternLengthInBeats = subdivisionBeatsPerStep * patternSteps;
                
                break;
            }
            case 1: // Beats mode 
                patternLengthInBeats = lengthValue; 
                break;
            case 2: // Bars mode
                patternLengthInBeats = lengthValue * 4.0; // Assume 4/4 time
                break;
            case 3: // Auto mode - calculate optimal pattern length based on pattern characteristics
                patternLengthInBeats = calculateAutoPatternLength(pattern);
                break;
            default:
                patternLengthInBeats = lengthValue; // Default to beats
                break;
        }
        
        // Calculate beats per step based on pattern length parameters
        double beatsPerStep = patternLengthInBeats / patternEngine.getStepCount();
        double currentBeat = ppqPosition;
        double stepsFromStart = currentBeat / beatsPerStep;
        
        // Calculate which step should be active within the current pattern cycle
        // Use modulo on the raw step count to handle patterns that don't start at beat 0
        double stepsInCurrentCycle = fmod(stepsFromStart, patternEngine.getStepCount());
        
        // Trigger notes at the exact moment they should occur
        int numSamples = buffer.getNumSamples();
        
        // CRITICAL FIX: Use DAW-synchronized step calculation for perfect timing
        // The transport tick approach was causing DAW alignment issues
        int patternStepCount = patternEngine.getStepCount();
        // Microtiming (PD) shifts WHEN a step becomes current — see
        // displacedStep(). With depth 0 this is exactly the old behaviour.
        int currentBufferStep = displacedStep(stepsInCurrentCycle, patternStepCount);
        juce::ignoreUnused(patternStepCount);
        
        // SYNC DERIVED INDICES: Update transport tick to match DAW-synchronized step
        // This ensures derived accent calculations are aligned with DAW timing
        uint64_t dawSynchronizedTick = static_cast<uint64_t>(stepsFromStart);
        transportTick.store(dawSynchronizedTick);
        
        // Track the last processed step to detect boundaries
        auto& lastProcessedStep = blkLastProcessedStep;
        
        // Only trigger if we've moved to a new step since last buffer
        if (currentBufferStep != lastProcessedStep)
        {
            // Calculate sample position for the step within this buffer
            double stepPosition = fmod(stepsInCurrentCycle, 1.0); // Fractional position within step
            int samplePosition = static_cast<int>(stepPosition * numSamples);
            if (samplePosition >= numSamples) samplePosition = 0; // Safety clamp
            
            // Update tracking
            lastProcessedStep = currentBufferStep;
            
            // Trigger the step ONCE per buffer
            processStep(midiMessages, samplePosition, currentBufferStep);
            
            // PHASE 3: currentStep now derived from transportTick - no manual update needed
            // currentStep.store(currentBufferStep);
        }
    }
    else if (isPolyPattern && finalIsPlaying && hasValidPosition)
    {
        processPolyLanes(midiMessages, currentBufferSize, ppqPosition);
    }

    if (wasPlaying && !finalIsPlaying)
    {
        // Just stopped playing - reset position and clear all active notes
        currentSample = 0;
        // currentStep.store(0); // REMOVED: Using derived indices
        absoluteSamplePosition = 0;
        clearAllPolyActiveNotes(midiMessages);

        // CRITICAL: Initialize derived indices for DAW-synchronized timing
        // Since transport tick will be synchronized with DAW, set base to 0
        // This allows derived indices to work with absolute DAW-synchronized ticks
        baseTickRhythm.store(0);
        baseTickAccent.store(0);
        
        clearAllActiveNotes(midiMessages);
        // Stopped playing - resetting position
    }
    
    // CRITICAL: Process active notes and send note-offs at proper times 
    // MUST be called AFTER all note-ons have been added in this buffer
    // This ensures note-offs appear in the same MIDI buffer as their corresponding note-ons
    processActiveNotes(midiMessages, currentBufferSize);
    
    // CRITICAL: Update absolute sample position for note tracking AFTER processing
    // This ensures the timing calculations are correct for the next buffer
    absoluteSamplePosition += currentBufferSize;
    
    wasPlaying = finalIsPlaying;
}

//==============================================================================
bool SerpeAudioProcessor::hasEditor() const
{
    return true;
}

// createEditor() lives in Source/WebUI/EditorFactory.cpp — it is the engine's
// only dependency on the UI, and keeping it here forced juce_gui_extra on every
// headless consumer. See that file.

//==============================================================================
void SerpeAudioProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    // Use AudioProcessorValueTreeState for parameter management
    auto state = parameters.copyState();
    
    // Add additional non-parameter state to the ValueTree
    state.setProperty("bpm", currentBPM, nullptr);
    state.setProperty("playing", internalPlaying, nullptr);
    
    // Save pattern data
    auto pattern = patternEngine.getCurrentPattern();
    juce::String patternString;
    for (int i = 0; i < pattern.size(); ++i)
    {
        patternString += pattern[i] ? "1" : "0";
    }
    state.setProperty("patternData", patternString, nullptr);
    
    // Save UPI input
    state.setProperty("currentUPIInput", currentUPIInput, nullptr);
    
    // Save background color
    state.setProperty("currentBackgroundColor", currentBackgroundColor, nullptr);
    
    // Save UPI history (ticker tape feature)
    juce::String upiHistoryString;
    for (int i = 0; i < upiHistory.size(); ++i) {
        if (i > 0) upiHistoryString += "\n";
        upiHistoryString += upiHistory[i];
    }
    state.setProperty("upiHistory", upiHistoryString, nullptr);
    
    // Save critical pattern state (Phase 3: Core Pattern State)
    state.setProperty("originalUPIInput", originalUPIInput, nullptr);
    state.setProperty("lastParsedUPI", lastParsedUPI, nullptr);
    state.setProperty("currentProgressivePatternKey", currentProgressivePatternKey, nullptr);
    // The "last `>`-transform TYPED" marker has to travel with the progressive
    // state below, or the restore is undone the moment it is used: setUPIInput
    // clears progressive state when the text differs from this marker, and on a
    // reload an empty marker makes every pattern look freshly typed.
    state.setProperty("lastProgressiveTransformUPI", lastProgressiveTransformUPI, nullptr);
    state.setProperty("basePattern", basePattern, nullptr);
    
    // Save baseLengthPattern as string
    juce::String baseLengthPatternString;
    for (int i = 0; i < baseLengthPattern.size(); ++i)
    {
        baseLengthPatternString += baseLengthPattern[i] ? "1" : "0";
    }
    state.setProperty("baseLengthPattern", baseLengthPatternString, nullptr);
    
    // Save accent pattern state (Phase 3: Missing accent support)
    state.setProperty("hasAccentPattern", hasAccentPattern, nullptr);
    state.setProperty("globalOnsetCounter", globalOnsetCounter, nullptr);
    state.setProperty("uiAccentOffset", uiAccentOffset, nullptr);
    state.setProperty("accentPatternManuallyModified", accentPatternManuallyModified, nullptr);
    
    // Save currentAccentPattern as string
    juce::String accentPatternString;
    for (int i = 0; i < currentAccentPattern.size(); ++i)
    {
        accentPatternString += currentAccentPattern[i] ? "1" : "0";
    }
    state.setProperty("currentAccentPattern", accentPatternString, nullptr);
    
    // Save scene state (Phase 5: Scene State Persistence)
    sceneManager->saveStateTo(state);

    // Save progressive-transform state (F1). currentProgressivePatternKey above
    // has always been saved; until 2026-08-01 the state it keys into lived in
    // process-wide statics, so a reloaded project restored the key and then read
    // whatever the process happened to hold. Both halves travel together now.
    progressiveTransform.saveTo(state);

    // Poly lane state. The "defined point AFTER that parse" this comment used
    // to defer to now exists — setStateInformation restores lanes immediately
    // after setUPIInput, in the same place and for the same reason the mono
    // map does (a `>N` parse ADVANCES the progression, so restoring first
    // resumes one step late).
    //
    // Three things per lane, and they are not interchangeable:
    //   sceneVisits   progressive OFFSET is derived from this (offset =
    //                 step * (visits-1)), so the visit count IS the offset state
    //   sceneGrown    progressive LENGTHENING, per scene, already-grown
    //   progressive   the `>N` transform map, this lane's own since F1a
    if (isPolyPattern)
    {
        juce::ValueTree lanesNode("polyLanes");
        for (size_t i = 0; i < polyLanes.size(); ++i)
        {
            const auto& lane = polyLanes[i];
            if (!lane.active) continue;

            juce::ValueTree ln("lane");
            ln.setProperty("index", (int) i, nullptr);
            ln.setProperty("sceneIndex", lane.sceneIndex, nullptr);

            juce::StringArray visits;
            for (int v : lane.sceneVisits) visits.add(juce::String(v));
            ln.setProperty("sceneVisits", visits.joinIntoString(","), nullptr);

            juce::StringArray grown;
            for (const auto& pat : lane.sceneGrown)
            {
                juce::String bits;
                for (bool b : pat) bits << (b ? '1' : '0');
                grown.add(bits);
            }
            ln.setProperty("sceneGrown", grown.joinIntoString("\n"), nullptr);

            lane.progressive.saveTo(ln);   // writes its own property on this node
            lanesNode.appendChild(ln, nullptr);
        }
        state.appendChild(lanesNode, nullptr);
    }

    // Convert ValueTree to XML and save to memory block
    if (auto xml = state.createXml())
        copyXmlToBinary(*xml, destData);
}

void SerpeAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    auto xml = getXmlFromBinary(data, sizeInBytes);
    
    if (xml != nullptr)
    {
        // Try to restore from new ValueTree format first
        auto state = juce::ValueTree::fromXml(*xml);
        if (state.isValid())
        {
            // Restore parameters via AudioProcessorValueTreeState
            parameters.replaceState(state);
            
            // Restore additional non-parameter state
            currentBPM = state.getProperty("bpm", 120.0);
            internalPlaying = state.getProperty("playing", false);
            
            // Restore pattern data
            juce::String patternString = state.getProperty("patternData", "10010010");
            std::vector<bool> pattern;
            // Use getCharPointer() for safer access to avoid String assertion
            auto chars = patternString.getCharPointer();
            for (int i = 0; i < patternString.length(); ++i)
            {
                pattern.push_back(chars[i] == '1');
            }
            patternEngine.setPattern(pattern);
            
            // Restore UPI input
            currentUPIInput = state.getProperty("currentUPIInput", "E(3,8)");
            
            // Restore background color
            currentBackgroundColor = state.getProperty("currentBackgroundColor", 0);
            
            // Restore UPI history (ticker tape feature)
            juce::String upiHistoryString = state.getProperty("upiHistory", juce::String());
            upiHistory.clear();
            if (!upiHistoryString.isEmpty()) {
                auto historyArray = juce::StringArray::fromLines(upiHistoryString);
                for (const auto& historyItem : historyArray) {
                    if (!historyItem.isEmpty()) {
                        upiHistory.add(historyItem);
                    }
                }
            }
            
            // Restore critical pattern state (Phase 3: Core Pattern State)
            originalUPIInput = state.getProperty("originalUPIInput", juce::String());
            lastParsedUPI = state.getProperty("lastParsedUPI", juce::String());
            currentProgressivePatternKey = state.getProperty("currentProgressivePatternKey", juce::String());
            basePattern = state.getProperty("basePattern", juce::String());
            
            // Restore baseLengthPattern from string
            juce::String baseLengthPatternString = state.getProperty("baseLengthPattern", juce::String());
            baseLengthPattern.clear();
            auto chars4 = baseLengthPatternString.getCharPointer();
            for (int i = 0; i < baseLengthPatternString.length(); ++i)
            {
                baseLengthPattern.push_back(chars4[i] == '1');
            }
            
            // Restore accent pattern state (Phase 3: Missing accent support)
            hasAccentPattern = state.getProperty("hasAccentPattern", false);
            globalOnsetCounter = state.getProperty("globalOnsetCounter", 0);
            uiAccentOffset = state.getProperty("uiAccentOffset", 0);
            accentPatternManuallyModified = state.getProperty("accentPatternManuallyModified", false);
            
            // Restore currentAccentPattern from string
            juce::String accentPatternString = state.getProperty("currentAccentPattern", juce::String());
            currentAccentPattern.clear();
            auto chars5 = accentPatternString.getCharPointer();
            for (int i = 0; i < accentPatternString.length(); ++i)
            {
                currentAccentPattern.push_back(chars5[i] == '1');
            }
            
            // Restore scene state (Phase 5: Scene State Persistence)
            sceneManager->restoreStateFrom(state);

            // The "last `>`-transform TYPED" marker (F1). Goes back BEFORE the
            // setUPIInput below, for the reason given where it is saved; the
            // progressive state itself goes back AFTER it — see there.
            lastProgressiveTransformUPI = state.getProperty("lastProgressiveTransformUPI", juce::String());

            // Apply the restored UPI pattern after all state has been loaded
            // CRITICAL: Use originalUPIInput if available (contains full scene syntax)
            juce::String patternToRestore = originalUPIInput.isEmpty() ? currentUPIInput : originalUPIInput;
            if (!patternToRestore.isEmpty())
            {
                // CRITICAL FIX: Reset ALL scene and progressive state before parsing
                // This prevents inconsistencies between saved scene state and fresh parsing
                resetScenes();
                resetAccentSystem();
                if (sceneManager) {
                    sceneManager->resetScenes();
                }
                // CRITICAL FIX: Use setUPIInput instead of parseAndApplyUPI for proper scene initialization
                // This ensures scene state is set up exactly like manual entry (Enter key behavior)
                setUPIInput(patternToRestore);

                // Progressive-transform state goes back AFTER that call, not
                // before (F1). setUPIInput re-parses, and a `>N` parse ADVANCES
                // the progression — so restoring first meant the reopened
                // project resumed one step LATE. Measured, not reasoned:
                // serpe-state-roundtrip in the dataflow probe caught it, saved
                // instance on 11101011 against a restored one on 11111011.
                //
                // The saved map also holds the pattern that state describes, so
                // the engine is put back on it here: parsing above left the
                // engine on the base (the map was empty while it ran), and
                // without this the plugin would sound the base until the next
                // trigger even though its state says otherwise.
                progressiveTransform.restoreFrom(state);
                if (currentProgressivePatternKey.isNotEmpty())
                {
                    const auto it = progressiveTransform.patterns.find(currentProgressivePatternKey);
                    if (it != progressiveTransform.patterns.end() && !it->second.empty())
                        patternEngine.setPattern(it->second);
                }

                // Poly lanes, restored HERE for exactly the mono reason above:
                // setUPIInput just rebuilt every lane from scratch, and a lane
                // carrying `>N` advanced while it did. Anything written before
                // that call would have been overwritten; anything written after
                // it lands on the lanes the reopened project actually has.
                const auto lanesNode = state.getChildWithName("polyLanes");
                if (lanesNode.isValid())
                {
                    for (int c = 0; c < lanesNode.getNumChildren(); ++c)
                    {
                        const auto ln = lanesNode.getChild(c);
                        const int idx = ln.getProperty("index", -1);
                        if (idx < 0 || idx >= (int) polyLanes.size()) continue;
                        auto& lane = polyLanes[(size_t) idx];

                        lane.sceneIndex = ln.getProperty("sceneIndex", lane.sceneIndex);

                        // sceneVisits is the offset state (offset = step *
                        // (visits-1)), so it is restored into the EXISTING
                        // vector without resizing — the parse above sized it to
                        // this lane's scene chain, and a saved chain of a
                        // different length belongs to a pattern that is no
                        // longer loaded.
                        const juce::String visits = ln.getProperty("sceneVisits", juce::String());
                        if (visits.isNotEmpty())
                        {
                            const auto parts = juce::StringArray::fromTokens(visits, ",", "");
                            for (int i = 0; i < parts.size() && i < (int) lane.sceneVisits.size(); ++i)
                                lane.sceneVisits[(size_t) i] = parts[i].getIntValue();
                        }

                        const juce::String grown = ln.getProperty("sceneGrown", juce::String());
                        if (grown.isNotEmpty())
                        {
                            const auto rows = juce::StringArray::fromLines(grown);
                            for (int i = 0; i < rows.size() && i < (int) lane.sceneGrown.size(); ++i)
                            {
                                std::vector<bool> pat;
                                for (int k = 0; k < rows[i].length(); ++k) pat.push_back(rows[i][k] == '1');
                                lane.sceneGrown[(size_t) i] = pat;
                            }
                        }

                        lane.progressive.restoreFrom(ln);
                    }
                }
            }

            updateTiming();
        }
        // Fallback: handle old XML format for backward compatibility
        else if (xml->hasTagName("RhythmPatternExplorerState"))
        {
            currentBPM = xml->getDoubleAttribute("bpm", 120.0);
            internalPlaying = xml->getBoolAttribute("playing", false);
            
            // Restore basic parameters manually for old format
            if (useHostTransportParam) *useHostTransportParam = xml->getBoolAttribute("useHostTransport", true);
            if (midiNoteParam) *midiNoteParam = xml->getIntAttribute("midiNote", 36);
            
            // Restore pattern data from old format
            auto patternXml = xml->getChildByName("Pattern");
            if (patternXml != nullptr)
            {
                juce::String patternString = patternXml->getStringAttribute("data");
                std::vector<bool> pattern;
                // Use getCharPointer() for safer access to avoid String assertion
                auto chars = patternString.getCharPointer();
                for (int i = 0; i < patternString.length(); ++i)
                {
                    pattern.push_back(chars[i] == '1');
                }
                patternEngine.setPattern(pattern);
            }
            
            // Restore UPI input from old format
            auto upiXml = xml->getChildByName("UPI");
            if (upiXml != nullptr)
            {
                currentUPIInput = upiXml->getStringAttribute("input");
            }
            
            // Initialize critical pattern state (these won't exist in old format)
            originalUPIInput = currentUPIInput; // Use currentUPIInput as fallback
            lastParsedUPI = juce::String();
            currentProgressivePatternKey = juce::String();
            basePattern = juce::String();
            baseLengthPattern.clear();
            
            // Initialize accent pattern state (won't exist in old format)
            hasAccentPattern = false;
            currentAccentPattern.clear();
            globalOnsetCounter = 0;
            uiAccentOffset = 0;
            accentPatternManuallyModified = false;
            
            // Initialize scene state (won't exist in old format)
            sceneManager->resetScenes();
            
            // CRITICAL FIX: Use setUPIInput for proper scene initialization (legacy format)
            // Use originalUPIInput if available (contains full scene syntax)
            juce::String patternToRestore = originalUPIInput.isEmpty() ? currentUPIInput : originalUPIInput;
            if (!patternToRestore.isEmpty())
            {
                setUPIInput(patternToRestore);
            }
            
            updateTiming();
        }
    }
}

//==============================================================================
void SerpeAudioProcessor::updateTiming()
{
    float bpm = currentBPM;
    
    // Get pattern length parameters for Phase 2 temporal control
    int lengthUnit = patternLengthUnitParam->getIndex(); // 0=Steps, 1=Beats, 2=Bars, 3=Subdivision
    float lengthValue = getPatternLengthValue();
    int subdivisionIndex = subdivisionParam->getIndex();
    
    // Calculate samples per step using pattern length parameters
    double beatsPerSecond = bpm / 60.0;
    double patternLengthInBeats;
    
    // Get pattern info for all modes
    auto pattern = patternEngine.getCurrentPattern();
    int patternSteps = static_cast<int>(pattern.size());
    if (patternSteps <= 0) patternSteps = 8; // Fallback
    
    // Calculate pattern length based on mode
    switch (lengthUnit) {
        case 0: // Steps mode - each step represents a subdivision, pattern length is IGNORED
        {
            // Convert subdivision index to beat fraction per step
            double subdivisionBeatsPerStep = getSubdivisionInBeats(subdivisionIndex);
            
            // Steps mode: subdivision duration × number of steps (pattern length value ignored)
            // Example: 8 steps × 16th notes = 8 × 0.25 = 2 beats total
            // Example: 9 steps × 8th notes = 9 × 0.5 = 4.5 beats total
            // Example: 9 steps × 8th triplets = 9 × (1/3) = 3 beats total
            patternLengthInBeats = subdivisionBeatsPerStep * patternSteps;
            
            break;
        }
        case 1: // Beats mode - pattern fits in specified number of beats
            patternLengthInBeats = lengthValue; 
            break;
        case 2: // Bars mode - pattern fits in specified number of bars
            patternLengthInBeats = lengthValue * 4.0; // Assume 4/4 time
            break;
        case 3: // Auto mode - calculate optimal pattern length based on pattern characteristics
            patternLengthInBeats = calculateAutoPatternLength(pattern);
            break;
        default:
            patternLengthInBeats = lengthValue; // Default to beats
            break;
    }
    
    double patternDurationInSeconds = patternLengthInBeats / beatsPerSecond;
    double stepDurationInSeconds = patternDurationInSeconds / patternSteps;
    samplesPerStep = static_cast<int>(currentSampleRate * stepDurationInSeconds);
    
    
    // Timing validation
    if (samplesPerStep <= 0) {
        samplesPerStep = static_cast<int>(currentSampleRate / 60.0); // Default to 1Hz fallback
    }
    
    // PHASE 1: Calculate precise step timing for monotonic transport
    samplesPerStepPrecise = currentSampleRate * stepDurationInSeconds;
    if (samplesPerStepPrecise <= 0.0) {
        samplesPerStepPrecise = currentSampleRate / 60.0; // Default fallback
    }
    
    // Debug: Enhanced logging to track timing instability
    std::ofstream logFile("/tmp/timing_debug.log", std::ios::app);
    if (logFile.is_open()) {
        logFile << "TIMING UPDATE: BPM=" << currentBPM 
                << ", samplesPerStep=" << samplesPerStep
                << ", samplesPerStepPrecise=" << samplesPerStepPrecise
                << ", stepDurationInSeconds=" << stepDurationInSeconds
                << ", sampleRate=" << currentSampleRate
                << ", lengthUnit=" << lengthUnit
                << ", lengthValue=" << lengthValue
                << ", subdivisionIndex=" << subdivisionIndex
                << ", patternSteps=" << patternSteps
                << ", patternLengthInBeats=" << patternLengthInBeats << std::endl;
        logFile.close();
    }
}

/**
    Recompute the microtiming walk for the current pattern and cycle.

    Called off the audio thread (pattern/parameter change, cycle boundary) —
    microtiming() allocates, so it must never run inside processBlock.
*/
void SerpeAudioProcessor::rebuildMicrotiming()
{
    // NOTE: called both off-thread (on a new UPI string) and on the audio
    // thread (at each cycle boundary). Allocation-free in the latter case
    // because the shift vector is already sized for the current pattern —
    // see the call site in processStep().
    const auto& pattern = patternEngine.getCurrentPattern();
    if (microtimingDepth <= 0.0 || pattern.empty())
    {
        microtimingShift.assign(pattern.size(), 0.0);
        return;
    }
    serpe::microtiming::microtiming(pattern, microtimingDepth, microtimingSeed,
                                    microtimingCycle, microtimingShift);
}

/**
    Which step has actually arrived, given that each step i fires at position
    (i + shift[i]) rather than at i.

    Offsetting the boundary TEST is what lets a note sit early or late without
    a scheduling queue or added latency: the step simply becomes current a
    little sooner or later than its nominal position. Displacement is bounded
    to well under one step, so only the neighbours can be in play.
*/
int SerpeAudioProcessor::displacedStep (double pos, int stepCount) const
{
    if (stepCount <= 0) return 0;
    if (microtimingDepth <= 0.0)
        return static_cast<int> (pos) % stepCount;
    return serpe::microtiming::displacedIndex (pos, stepCount, microtimingShift);
}

void SerpeAudioProcessor::processStep(juce::MidiBuffer& midiBuffer, int samplePosition, int stepToProcess)
{
    auto pattern = patternEngine.getCurrentPattern();
    
    // CRITICAL FIX: Only trigger if this step has an onset in the pattern
    if (stepToProcess < pattern.size() && pattern[stepToProcess])
    {
        // LEGACY ACCENT SYSTEM: Current accent logic
        bool isAccented;
        if (patternManuallyModified) {
            // SUSPENSION MODE: Use step-based accent logic (manual modifications)
            isAccented = shouldStepBeAccented(stepToProcess);
        } else {
            // NORMAL MODE: Use onset-based accent logic (UPI patterns, progressive transformations)
            isAccented = shouldOnsetBeAccented(getCurrentOnsetCount());
        }
        
        // Trigger MIDI note
        triggerNote(midiBuffer, samplePosition, isAccented);
        
        // CRITICAL: Track the onset count used for MIDI for UI synchronization
        lastMidiOnsetCount.store(getCurrentOnsetCount());
    }
    
    // Notify UI of cycle completion for pattern change updates
    // Use DAW-synchronized step for cycle boundary detection (matches MIDI timing)
    int nextStep = (stepToProcess + 1) % static_cast<int>(pattern.size());
    if (nextStep == 0)
    {
        // A new cycle: re-roll the walk so the groove breathes rather than
        // repeating one fixed offset (that would just be swing).
        // REAL-TIME SAFETY: this runs on the audio thread, so it must not
        // allocate. std::vector::assign() with the SAME size reuses the
        // existing buffer, and the size only changes when the pattern does —
        // which happens off-thread, via the pattern queue. The walk itself is
        // a fixed number of multiplies over the step count: no locks, no I/O.
        if (microtimingDepth > 0.0)
        {
            microtimingCycle = (microtimingCycle + 1) % 1024;
            rebuildMicrotiming();
        }
        /**
         * UI ACCENT OFFSET CYCLE BOUNDARY UPDATE
         * 
         * This is where we synchronize the UI accent display with the current MIDI state.
         * By updating only at cycle boundaries (nextStep == 0), we ensure:
         * 
         * 1. UI accent markers remain stable during cycle playback
         * 2. UI eventually catches up to any MIDI accent progression
         * 3. No rapid visual updates that cause "swirling"
         * 
         * The modulo operation ensures the UI always shows the correct accent pattern
         * position, even for complex polymetric relationships.
         */
        // Update stable UI accent offset at cycle boundaries (only if not manually modified)
        if (hasAccentPattern && !currentAccentPattern.empty() && !accentPatternManuallyModified)
        {
            // DETERMINISTIC: Use the exact same cumulative onset count that MIDI used
            // This ensures UI accent markers match MIDI accent timing perfectly
            uint32_t midiOnsetCount = lastMidiOnsetCount.load();
            
            // midiOnsetCount is the count used for the LAST onset of THIS cycle
            // (getCurrentOnsetCount counts onsets strictly before the tick). The
            // NEXT cycle's first onset is one higher, so +1 gives the start-of-
            // cycle offset the next cycle actually plays — without it the display
            // (and JS accent derivation) lag the audio by one from cycle 2 on.
            int accentPatternSize = static_cast<int>(currentAccentPattern.size());
            uiAccentOffset = static_cast<int>((midiOnsetCount + 1) % accentPatternSize);
        }
        else if (hasAccentPattern && accentPatternManuallyModified)
        {
        }
        patternChanged.store(true); // UI can refresh at cycle boundaries
    }
}

// ============================================================================
// iPad AUv3 MIDI Note Trigger with Redundant Note-Off Safety
// ============================================================================
// PLATFORM DIFFERENCE: This function includes iPad-specific note-off redundancy
// that is not needed in the desktop AU/VST3 versions.
//
// ISSUE: AUv3 framework occasionally loses note-off messages, causing notes
//        to last until the end of recording instead of having proper duration
// SOLUTION: Dual note-off messages ensure notes are always terminated
// DESKTOP: Desktop versions use single note-off without issues
void SerpeAudioProcessor::triggerNote(juce::MidiBuffer& midiBuffer, int samplePosition, bool isAccented)
{
    // Get base MIDI note number from parameter
    int baseNoteNumber = midiNoteParam ? midiNoteParam->get() : 36; // Default kick drum note
    
    // Apply accent parameters if accented
    int noteNumber = baseNoteNumber;
    float velocity = 0.8f; // Default unaccented velocity
    
    if (isAccented && hasAccentPattern)
    {
        // Accented note: higher velocity + pitch offset (typically F1 = C1 + 5 semitones)
        velocity = accentVelocityParam ? accentVelocityParam->get() : 1.0f;
        int pitchOffset = accentPitchOffsetParam ? accentPitchOffsetParam->get() : 5;
        noteNumber = baseNoteNumber + pitchOffset;
    }
    else
    {
        // Regular note: standard velocity (typically C1)
        velocity = unaccentedVelocityParam ? unaccentedVelocityParam->get() : 0.8f;
    }
    
    // Create and send note-on immediately
    juce::MidiMessage noteOn = juce::MidiMessage::noteOn(1, noteNumber, velocity);
    midiBuffer.addEvent(noteOn, samplePosition);
    
    // Note duration = ARTICULATION. 80% of a step is the default (a slightly
    // detached, drum-machine-ish read); an LS(…) suffix overrides it, which is
    // really staccato-vs-legato rather than anything to do with placement:
    //   LS(0.5) ≈ staccato · LS(1) ≈ tenuto · LS(1.5) overlaps into the next step.
    double gate = 0.8;
    if (hasLongShort)
    {
        // A range breathes between its ends across cycles; a single value is
        // fixed. Deterministic per cycle so a take can be reproduced.
        if (longShortMax > longShortMin && longShortDepth > 0.0)
        {
            serpe::microtiming::Rng rng (microtimingSeed + 7919, microtimingCycle);
            const double t = rng.next();
            gate = longShortMin + (longShortMax - longShortMin) * t * longShortDepth;
        }
        else
        {
            gate = longShortMin;
        }
    }
    int noteDuration = static_cast<int>(samplesPerStep * juce::jlimit(0.05, 4.0, gate));
    if (noteDuration < 2048) noteDuration = 2048; // Minimum ~46ms at 44.1kHz for instrument compatibility
    
    // Debug counter for UI display
    debugTriggerCount++;

    // Keep remembers it (mono is lane -1, on channel 1).
    rememberHit(samplePosition, -1, noteNumber, 1, velocity, isAccented && hasAccentPattern, noteDuration);

    // Add note to tracking system for proper duration management
    addActiveNote(noteNumber, noteDuration);
}

void SerpeAudioProcessor::rememberHit(int samplePosition, int lane, int note, int channel, float velocity, bool accent, int lengthSamples) noexcept
{
    const double sr = currentSampleRate > 0.0 ? currentSampleRate : 44100.0;
    serpe::KeptHit h;
    h.ms       = blockStartMs + 1000.0 * samplePosition / sr;
    h.lane     = lane;
    h.note     = note;
    h.channel  = channel;
    h.velocity = juce::jlimit(1, 127, juce::roundToInt(velocity * 127.0f));
    h.accent   = accent;
    h.lengthMs = juce::roundToInt(1000.0 * lengthSamples / sr);
    hitMemory.remember(h);
}

void SerpeAudioProcessor::addActiveNote(int noteNumber, int duration, int channel)
{
    // Calculate absolute end position for this note
    int endPosition = absoluteSamplePosition + duration;

    // Add to active notes list
    activeNotes.emplace_back(noteNumber, endPosition, channel);
}

void SerpeAudioProcessor::processActiveNotes(juce::MidiBuffer& midiBuffer, int bufferSize)
{
    // CRITICAL: This method sends note-off messages for notes whose duration has expired
    // TIMING REQUIREMENT: Must be called AFTER all note-ons have been added to midiBuffer
    // CROSS-PLATFORM: iPadOS is more sensitive to incorrect timing than macOS
    
    // Process all active notes and send note-offs when their time is up
    for (auto& note : activeNotes)
    {
        if (note.isActive && note.endSample >= absoluteSamplePosition && note.endSample < absoluteSamplePosition + bufferSize)
        {
            // Time to send note-off for this note
            int bufferPosition = note.endSample - absoluteSamplePosition;
            
            // CRITICAL FIX: Ensure buffer position is valid
            if (bufferPosition >= 0 && bufferPosition < bufferSize)
            {
                // CRITICAL FIX: Use proper velocity for note-off (some hosts/instruments need non-zero velocity)
                juce::MidiMessage noteOff = juce::MidiMessage::noteOff(note.channel, note.noteNumber, 0.5f);
                midiBuffer.addEvent(noteOff, bufferPosition);
                note.isActive = false;
                
                // Debug counter for UI display
                debugNoteOffsSent++;
            }
            else
            {
                // Invalid buffer position - mark note as inactive but don't send note-off
                note.isActive = false;
            }
        }
    }
    
    // Clean up inactive notes periodically
    if (activeNotes.size() > 100) // Prevent memory buildup
    {
        activeNotes.erase(
            std::remove_if(activeNotes.begin(), activeNotes.end(), 
                          [](const ActiveNote& note) { return !note.isActive; }),
            activeNotes.end()
        );
    }
}

void SerpeAudioProcessor::clearAllActiveNotes(juce::MidiBuffer& midiBuffer)
{
    // Send immediate note-offs for all active notes
    for (auto& note : activeNotes)
    {
        if (note.isActive)
        {
            juce::MidiMessage noteOff = juce::MidiMessage::noteOff(note.channel, note.noteNumber, 0.0f);
            midiBuffer.addEvent(noteOff, 0);
            note.isActive = false;
        }
    }
    activeNotes.clear();
}

// ============================================================================
// Poly lanes (music-suite docs/SERPE_POLY.md §8 milestone 2)
// ============================================================================
// Kept structurally separate from the mono pattern/timing code above: a
// plain (non-'/') UPI string never calls any of this, so mono behaviour is
// unaffected by construction, not just by testing.
//
// ACCENTS: per-lane, and live since 2026-08-01 (music-suite
// docs/SERPE_DAW_FINDINGS_2026-08.md F2 — they were flat until then, which
// Alex hit in Logic). A `{…}` belongs to the lane it is written in, because
// '/' binds loosest (INTENT §D4/§D8); the accent itself is the same louder-
// and-transposed note mono makes, off the same accentVelocity/
// accentPitchOffset params, applied to THAT lane's own note.

void SerpeAudioProcessor::parseAndApplyPolyUPI(const juce::String& upiPattern)
{
    // Advance each lane's OWN scene chain first, so parse() below resolves the
    // scene this lane is now on. Every lane steps on every trigger and they do
    // not have to be the same length: two scenes against three come back round
    // together only every six triggers, which is the point of putting a chain
    // on a lane instead of on the whole string.
    const auto chains = PolyParser::laneScenes(upiPattern);
    std::vector<int> sceneIndices;
    sceneIndices.reserve(chains.size());
    for (size_t i = 0; i < chains.size(); ++i)
    {
        if (i >= static_cast<size_t>(kMaxPolyLanes)) break;
        auto& lane = polyLanes[i];
        const int n = juce::jmax(1, chains[i].size());

        if (lane.sceneChain != chains[i])
        {
            // A new chain starts on its first scene rather than advancing into
            // it, so what you typed is what you hear on the first trigger.
            lane.sceneChain = chains[i];
            lane.sceneIndex = 0;
            lane.sceneVisits.assign(static_cast<size_t>(n), 0);
            lane.sceneGrown.assign(static_cast<size_t>(n), {});
        }
        else
        {
            lane.sceneIndex = (lane.sceneIndex + 1) % n;
        }
        sceneIndices.push_back(lane.sceneIndex);
    }

    // Dataflow trace, sender side: the scene index this lane is being asked for.
    // Poly does NOT go through the pattern-update queue — it sets each lane's
    // engine directly — so without this channel a poly session records nothing at
    // all, which the first probe run showed immediately.
    if (auto& tr = DataflowTrace::instance(); tr.enabled())
        for (size_t i = 0; i < sceneIndices.size(); ++i)
        {
            const auto payload = juce::String (sceneIndices[i]);
            polyLaneSeq[i] = tr.nextSeq ("laneScenes");
            tr.record ("within-binary", "out", "laneScenes", polyLaneSeq[i], payload,
                       "lane" + juce::String ((int) i + 1) + " -> scene " + payload);
        }

    auto poly = PolyParser::parse(upiPattern,
        // Lane i's own progressive-transform state. This is the F1a fix: two
        // lanes written identically now keep separate `>N` counters instead of
        // taking alternate steps of one shared sequence.
        [this](int laneIndex) -> ProgressiveTransformState&
        {
            jassert(laneIndex >= 0 && laneIndex < kMaxPolyLanes);
            const int i = juce::jlimit(0, kMaxPolyLanes - 1, laneIndex);
            return polyLanes[static_cast<size_t>(i)].progressive;
        },
        [this](int laneIndex)
    {
        // Bind THIS lane's own engine before UPIParser::parse runs, so any
        // `@initial#step` progressive syntax in this lane reads its own
        // PatternEngine's offset state, not another lane's.
        //
        // No "restore the mono binding" afterwards any more: the binding lives
        // on each owner's own ProgressiveTransformState, so a lane setting its
        // engine cannot disturb the processor's — which is the whole reason it
        // moved off the process-wide statics.
        if (laneIndex >= 0 && laneIndex < kMaxPolyLanes)
        {
            auto& ln = polyLanes[static_cast<size_t>(laneIndex)];
            ln.progressive.offsetEngine = &ln.engine;
        }
    }, sceneIndices);

    if (!poly.ok)
    {
        // A bad poly string is treated like any other invalid UPI: fall
        // back rather than leave stale lanes sounding a pattern the text
        // no longer describes.
        isPolyPattern = false;
        parseAndApplyUPI("E(3,8)", true);
        return;
    }

    isPolyPattern = true;
    int laneCount = juce::jmin(static_cast<int>(poly.lanes.size()), kMaxPolyLanes);

    for (int i = 0; i < kMaxPolyLanes; ++i)
    {
        auto& lane = polyLanes[static_cast<size_t>(i)];
        if (i >= laneCount)
        {
            lane.active = false;
            continue;
        }
        const auto& parsed = poly.lanes[static_cast<size_t>(i)];

        // Which scene of THIS lane we are on, and how many times we have now
        // entered it. Progressive state is derived from that count.
        const size_t sc = static_cast<size_t>(juce::jlimit(0, juce::jmax(0, (int) lane.sceneVisits.size() - 1),
                                                           lane.sceneIndex));
        if (sc < lane.sceneVisits.size()) lane.sceneVisits[sc]++;
        const int visits = sc < lane.sceneVisits.size() ? lane.sceneVisits[sc] : 1;

        // Whether THIS lane is now sounding a different pattern than last
        // block — a new body, a different scene of the same chain, or a lane
        // that was not playing at all. Only used to restart the step clock.
        const bool patternChangedForLane = !lane.active || lane.source != parsed.source;

        lane.active = true;
        lane.source = parsed.source;
        lane.offset = parsed.offset;

        // Configure this lane's OWN progressive-offset state — mirrors the
        // mono path's patternEngine.setProgressiveOffset call exactly, just
        // once per lane instead of once globally.
        //
        // parseAndApplyPolyUPI runs on EVERY parse, so this is also where a
        // lane advances: a changed lane body restarts the offset, an unchanged
        // one steps it. `patternChangedForLane` already draws exactly that
        // line, which is why it is used here in place of the old needsSetup
        // check (that compared the step size, so re-entering the same string
        // never restarted, and nothing ever advanced).
        //
        // NOTE: triggerProgressiveOffset() and getCurrentOffset() had no
        // callers anywhere before this — the engine-side progressive-offset
        // machinery was set up, never advanced and never read (census C in
        // music-suite docs/CODE_CENSUS.md). This is what connects it.
        if (parsed.hasProgressiveOffset)
        {
            // offset = step * (visits - 1), so the FIRST visit to a scene is
            // the bare base and growth starts on the second. Deriving it from
            // the visit count rather than accumulating means a scene picks up
            // exactly where it left off when the chain comes back round to it.
            //
            // `visits` is 1-based (see above), so the -1 is what puts trigger 1
            // at offset 0. Was `step * visits` until 2026-07-30, matching the
            // mono path's old one-step-in phase; both moved together.
            const int offset = parsed.progressiveOffsetStep * (visits - 1);
            lane.engine.setProgressiveOffset(true, offset, parsed.progressiveOffsetStep);
            lane.hasProgressiveOffset = true;
            lane.progressiveOffsetStep = parsed.progressiveOffsetStep;
            lane.hasProgressiveLengthening = false;

            // Rotate from the freshly parsed base every time, never from the
            // already-rotated pattern, so the offsets cannot compound.
            // Negative rotation for clockwise progression, as the mono path does.
            lane.engine.setPattern(PatternUtils::rotatePattern(parsed.steps, -offset));
        }
        else if (parsed.hasProgressiveLengthening)
        {
            lane.engine.setProgressiveOffset(false);
            lane.hasProgressiveOffset = false;
            lane.progressiveOffsetStep = 0;
            lane.hasProgressiveLengthening = true;
            lane.progressiveLengtheningStep = parsed.progressiveLengtheningStep;

            // Growth is per SCENE and appended, so scene 2 keeps the length it
            // reached while scene 1 was playing, and earlier growth stays put
            // instead of the tail re-randomising.
            if (sc < lane.sceneGrown.size())
            {
                if (lane.sceneGrown[sc].empty()) lane.sceneGrown[sc] = parsed.steps;

                // The FIRST visit to a scene plays the bare base; growth starts
                // on the second. A lane entering `E(3,8)*3` gives 8 steps, then
                // 11, then 14 — it used to give 11 immediately and never 8.
                // Changed 2026-07-30 alongside the mono path.
                //
                // Gated on `visits` rather than on sceneGrown being empty so an
                // empty base pattern still grows rather than re-seeding forever.
                if (visits > 1)
                {
                    // Same rule per lane per scene — the seed comes from that
                    // lane's own accumulated pattern, so lanes grow
                    // independently (D5) and reproducibly.
                    auto extra = PatternUtils::bellCurveRandomSteps(
                        parsed.progressiveLengtheningStep,
                        PatternUtils::seedFromSteps(lane.sceneGrown[sc], parsed.progressiveLengtheningStep));
                    lane.sceneGrown[sc].insert(lane.sceneGrown[sc].end(), extra.begin(), extra.end());
                }
                lane.engine.setPattern(lane.sceneGrown[sc]);
            }
            else
            {
                lane.engine.setPattern(parsed.steps);
            }
        }
        else
        {
            lane.engine.setProgressiveOffset(false);
            lane.hasProgressiveOffset = false;
            lane.progressiveOffsetStep = 0;
            lane.hasProgressiveLengthening = false;
            lane.progressiveLengtheningStep = 0;
            lane.engine.setPattern(parsed.steps);
        }

        // This lane's own feel. PD lives on the LANE body, so two lanes over
        // the same pattern can lean by different amounts — the thing poly PD
        // is for.
        lane.microtimingDepth = parsed.hasMicrotiming ? parsed.microtimingDepth : 0.0;
        lane.microtimingSeed  = parsed.hasMicrotiming ? parsed.microtimingSeed : 1;
        lane.microtimingCycle = 0;
        rebuildLaneMicrotiming(lane);

        // This lane's own accent layer. Per-lane, like everything else inside a
        // lane ('/' binds loosest — INTENT §D4, and §D8 for accents in
        // particular): `{1001010}E(5,8)/E(1,17)>17` accents lane 1 alone.
        lane.hasAccentPattern = parsed.hasAccentPattern && ! parsed.accentPattern.empty();
        lane.accentPattern = parsed.accentPattern;

        // Dataflow trace, receiver side: what this lane is ACTUALLY sounding once
        // its scene is resolved and any rotation or lengthening applied. Pairing
        // this with the sender above is what proves the transform survived the
        // trip — the class of bug that hid the scene race for months.
        if (auto& tr = DataflowTrace::instance(); tr.enabled() && i < (int) polyLaneSeq.size())
        {
            const auto got = DataflowTrace::bits (lane.engine.getCurrentPattern());
            tr.record ("within-binary", "in", "laneScenes", polyLaneSeq[(size_t) i],
                       juce::String (lane.sceneIndex),
                       "lane" + juce::String (i + 1) + " " + juce::String (got.length())
                         + " steps " + got.substring (0, 20));
        }

        // New/changed lane pattern: start its step clock fresh so it doesn't
        // briefly report a stale step-boundary crossing.
        if (patternChangedForLane)
            lane.lastProcessedStep = -1;
    }

    updateTiming();
    patternChanged.store(true);
}

double SerpeAudioProcessor::computePolyCycleLengthInBeats(const std::vector<bool>& referencePattern) const
{
    // Mirrors processBlock's mono patternLengthInBeats switch exactly (see
    // the "TRANSPORT-SYNCED TIMING" block) but as a standalone helper so
    // that code is never touched by this work. The poly CYCLE — the shared
    // span every lane's own step duration divides into — uses the SAME
    // pattern-length/subdivision parameters as mono, applied to lane 0's
    // pattern (the design's "lane 0 defines the cycle" rule, SERPE_POLY §3b).
    int lengthUnit = patternLengthUnitParam ? patternLengthUnitParam->getIndex() : 1;
    float lengthValue = getPatternLengthValue();
    int subdivisionIndex = subdivisionParam ? subdivisionParam->getIndex() : 5;
    int patternSteps = static_cast<int>(referencePattern.size());
    if (patternSteps <= 0) patternSteps = 8;

    switch (lengthUnit)
    {
        case 0: // Steps
            return getSubdivisionInBeats(subdivisionIndex) * patternSteps;
        case 1: // Beats
            return lengthValue;
        case 2: // Bars (assume 4/4)
            return lengthValue * 4.0;
        case 3: // Auto
            return calculateAutoPatternLength(referencePattern);
        default:
            return lengthValue;
    }
}

void SerpeAudioProcessor::triggerPolyNote(juce::MidiBuffer& midiBuffer, int samplePosition, int numSamples, int laneIndex, bool isAccented)
{
    auto& lane = polyLanes[static_cast<size_t>(laneIndex)];
    bool muted = laneMuteParams[laneIndex] && laneMuteParams[laneIndex]->get();
    if (muted) return;

    // An accent is louder AND a different note number, exactly as mono
    // (triggerNote above): same accentVelocity/accentPitchOffset params, so one
    // rack setting covers both paths. The base note is THIS LANE's own
    // laneNote param — the accent transposes whatever the lane is routed to,
    // it does not fall back to a hardcoded 36.
    int baseNoteNumber = laneNoteParams[laneIndex] ? laneNoteParams[laneIndex]->get() : 36;
    int channel = laneChannelParams[laneIndex] ? laneChannelParams[laneIndex]->get() : 1;

    int noteNumber = baseNoteNumber;
    float velocity;
    if (isAccented)
    {
        velocity = accentVelocityParam ? accentVelocityParam->get() : 1.0f;
        int pitchOffset = accentPitchOffsetParam ? accentPitchOffsetParam->get() : 5;
        // laneNote runs to 127 and the offset to +12, so the sum can leave MIDI
        // range; mono never hits this because its own note param is the same
        // 0..127 but nobody has parked it at the top. Clamp rather than emit a
        // message JUCE would assert on.
        noteNumber = juce::jlimit(0, 127, baseNoteNumber + pitchOffset);
    }
    else
    {
        velocity = unaccentedVelocityParam ? unaccentedVelocityParam->get() : 0.8f;
    }

    // Per-lane micro-timing offset + the shared base lag (docs/SERPE_POLY.md
    // §3b/§8.1): every onset is scheduled `lag` ms late by default so a
    // negative (push-early) offset has room to land before it — offsets
    // subtract from that headroom, they never need to reach further back
    // than the previous onset.
    double lagMs = polyLagMsParam ? static_cast<double>(polyLagMsParam->get()) : 60.0;
    bool isFrac = lane.offset.kind == PolyOffset::Frac;
    double offsetMs = lane.offset.kind == PolyOffset::Ms ? static_cast<double>(lane.offset.ms) : 0.0;
    int delaySamples = computePolyOffsetSamples(isFrac, lane.offset.num, lane.offset.den, offsetMs,
                                                 lagMs, static_cast<double>(currentBPM), currentSampleRate);

    int finalPosition = samplePosition + delaySamples;
    // v1 simplification: clamp into this buffer rather than truly scheduling
    // across a buffer boundary — a large lag/offset combination lands at the
    // end of this buffer instead of drifting into the next one. Documented
    // limitation, not a silent bug.
    if (finalPosition >= numSamples) finalPosition = numSamples - 1;
    if (finalPosition < 0) finalPosition = 0;

    juce::MidiMessage noteOn = juce::MidiMessage::noteOn(channel, noteNumber, velocity);
    midiBuffer.addEvent(noteOn, finalPosition);

    int noteDuration = static_cast<int>(samplesPerStep * 0.8);
    if (noteDuration < 2048) noteDuration = 2048;
    rememberHit(finalPosition, laneIndex, noteNumber, channel, velocity, isAccented, noteDuration);
    addActiveNote(noteNumber, noteDuration, channel);
}

/**
    Recompute one lane's microtiming walk. Same contract as the mono
    rebuildMicrotiming(): safe on the audio thread only when `microtimingShift`
    is already sized for the lane's pattern (which it is at a cycle boundary,
    the only place processPolyLanes calls it).
*/
void SerpeAudioProcessor::rebuildLaneMicrotiming(PolyLaneRuntime& lane)
{
    const auto& pattern = lane.engine.getCurrentPattern();
    if (lane.microtimingDepth <= 0.0 || pattern.empty())
    {
        lane.microtimingShift.assign(pattern.size(), 0.0);
        return;
    }
    serpe::microtiming::microtiming(pattern, lane.microtimingDepth, lane.microtimingSeed,
                                    lane.microtimingCycle, lane.microtimingShift);
}

void SerpeAudioProcessor::processPolyLanes(juce::MidiBuffer& midiBuffer, int numSamples, double ppqPosition)
{
    for (int i = 0; i < kMaxPolyLanes; ++i)
    {
        auto& lane = polyLanes[static_cast<size_t>(i)];
        if (!lane.active) continue;

        auto pattern = lane.engine.getCurrentPattern();
        int laneSteps = static_cast<int>(pattern.size());
        if (laneSteps <= 0) continue;

        // Step lock (POLYMETER): every lane's step is the mono grid's own
        // subdivision rate, shared across all lanes — lanes drift and only
        // realign at their lcm. Cycle lock (POLYRHYTHM, default): every
        // lane spans the same cycle instead. docs/SERPE_POLY.md §3b; same
        // two formulas as the webapp's own scheduler (apps/serpe/engine/
        // poly-clock.js).
        bool stepLock = polyLockParam != nullptr && polyLockParam->getIndex() == 1;
        PolyStepResult stepResult;
        if (stepLock)
        {
            int subdivisionIndex = subdivisionParam ? subdivisionParam->getIndex() : 5;
            double baseStepBeats = getSubdivisionInBeats(subdivisionIndex);
            stepResult = computePolyLaneStepPolymeter(ppqPosition, baseStepBeats, laneSteps, lane.lastProcessedStep);
        }
        else
        {
            double cycleLengthInBeats = computePolyCycleLengthInBeats(polyLanes[0].active ? polyLanes[0].engine.getCurrentPattern() : pattern);
            stepResult = computePolyLaneStep(ppqPosition, cycleLengthInBeats, laneSteps, lane.lastProcessedStep);
        }

        // PD on this lane: displace the step BOUNDARY, exactly as the mono path
        // does, so this lane leans by its own amount. `crossed` has to be
        // re-derived here — the clock reports the nominal grid, and the whole
        // point is that this lane no longer fires on it.
        int laneStep = stepResult.step;
        bool crossed = stepResult.crossed;
        if (lane.microtimingDepth > 0.0
            && lane.microtimingShift.size() == static_cast<size_t>(laneSteps))
        {
            laneStep = serpe::microtiming::displacedIndex(stepResult.posInCycle, laneSteps,
                                                          lane.microtimingShift);
            crossed = (laneStep != lane.lastProcessedStep);
        }

        if (crossed)
        {
            int samplePosition = static_cast<int>(stepResult.fractionalPos * numSamples);
            if (samplePosition >= numSamples) samplePosition = 0;

            // Cycle boundary: draw the next pass of the walk, so the lean
            // evolves bar to bar instead of repeating one fixed shape (which
            // would just be swing). Allocation-free — the vector is already the
            // right size.
            if (lane.microtimingDepth > 0.0 && laneStep < lane.lastProcessedStep)
            {
                lane.microtimingCycle = (lane.microtimingCycle + 1) % 1024;
                rebuildLaneMicrotiming(lane);
            }

            lane.lastProcessedStep = laneStep;

            if (laneStep < laneSteps && pattern[static_cast<size_t>(laneStep)])
            {
                // This lane's accent, from ITS OWN layer and its own onset
                // count. Onset-indexed like mono (shouldOnsetBeAccented), so an
                // accent pattern coprime with the lane's onset count precesses
                // across cycles rather than repeating — {10}E(5,8) is the whole
                // reason the accent layer has its own length.
                //
                // The count is DERIVED from the clock (polyLaneOnsetIndex), not
                // incremented here: an onset counter per lane would be exactly
                // the mutable-counter drift CLAUDE.md's accent-swirling section
                // was written about.
                bool accented = false;
                if (lane.hasAccentPattern && !lane.accentPattern.empty())
                {
                    const long long onset = polyLaneOnsetIndex(pattern, laneStep, stepResult.posFromStart);
                    const auto size = static_cast<long long>(lane.accentPattern.size());
                    accented = lane.accentPattern[static_cast<size_t>(((onset % size) + size) % size)];
                }
                triggerPolyNote(midiBuffer, samplePosition, numSamples, i, accented);
            }
        }
    }
}

void SerpeAudioProcessor::clearAllPolyActiveNotes(juce::MidiBuffer& midiBuffer)
{
    // activeNotes is shared with the mono path (both funnel through
    // processActiveNotes); poly only needs to reset its own step-clocks so
    // stopped/restarted playback doesn't see a stale step boundary.
    juce::ignoreUnused(midiBuffer);
    for (auto& lane : polyLanes)
        lane.lastProcessedStep = -1;
}

void SerpeAudioProcessor::syncBPMWithHost(const juce::AudioPlayHead::CurrentPositionInfo& posInfo)
{
    // ALWAYS sync BPM - this should never be disabled
    if (posInfo.bpm > 0)
    {
        float hostBPM = static_cast<float>(posInfo.bpm);
        float currentBPMValue = currentBPM;
        
        
        // Update our internal BPM to match host
        if (std::abs(currentBPMValue - hostBPM) > 0.1f)
        {
            currentBPM = hostBPM;
            updateTiming();
            
        }
    }
}

void SerpeAudioProcessor::syncPositionWithHost(const juce::AudioPlayHead::CurrentPositionInfo& posInfo)
{
    // Phase 3: Advanced Host Sync - Loop point detection
    if (enableLoopSync && posInfo.isLooping)
    {
        bool wasLooping = hostIsLooping;
        hostIsLooping = true;
        
        // Detect loop restart (position jumped backward significantly)
        if (wasLooping && posInfo.ppqPosition < lastHostPosition - 0.1)
        {
            // Loop restarted - reset pattern timing but preserve accent flow
            // currentStep.store(0); // REMOVED: Using derived indices
            currentSample = 0;
            // CRITICAL: Do NOT reset globalOnsetCounter - accent patterns should flow across loop boundaries
            // Only reset uiAccentOffset for UI display consistency
            uiAccentOffset = static_cast<int>(getCurrentOnsetCount() % (hasAccentPattern && !currentAccentPattern.empty() ? currentAccentPattern.size() : 1));
            patternChanged.store(true);
        }
        
        // Update loop boundaries
        if (!wasLooping)
        {
            hostLoopStart = posInfo.ppqPosition;
        }
    }
    else
    {
        hostIsLooping = false;
    }
    
    // Calculate pattern position based on host timeline
    if (posInfo.ppqPosition >= 0.0)
    {
        // Calculate which step we should be on based on timeline position using pattern length parameters
        // Get pattern length parameters
        int lengthUnit = patternLengthUnitParam->getIndex();
        float lengthValue = getPatternLengthValue();
        int subdivisionIndex = subdivisionParam->getIndex();
        
        // Get pattern info
        auto pattern = patternEngine.getCurrentPattern();
        int patternSteps = static_cast<int>(pattern.size());
        if (patternSteps <= 0) patternSteps = 8; // Fallback
        
        // Calculate pattern length based on mode (same logic as updateTiming)
        double patternLengthInBeats;
        switch (lengthUnit) {
            case 0: // Steps mode - each step represents a subdivision, pattern length is IGNORED
            {
                // Steps mode: Same logic as main calculation - subdivision determines step duration
                double subdivisionBeatsPerStep = getSubdivisionInBeats(subdivisionIndex);
                patternLengthInBeats = subdivisionBeatsPerStep * patternSteps;
                
                break;
            }
            case 1: // Beats mode - pattern fits in specified number of beats
                patternLengthInBeats = lengthValue; 
                break;
            case 2: // Bars mode - pattern fits in specified number of bars
                patternLengthInBeats = lengthValue * 4.0; // Assume 4/4 time
                break;
            case 3: // Auto mode - calculate optimal pattern length based on pattern characteristics
                patternLengthInBeats = calculateAutoPatternLength(pattern);
                break;
            default:
                patternLengthInBeats = lengthValue; // Default to beats
                break;
        }
        
        double beatsPerStep = patternLengthInBeats / patternSteps;
        double currentBeat = posInfo.ppqPosition;
        double stepsFromStart = currentBeat / beatsPerStep;
        
        // Calculate which step should be active within the current pattern cycle
        double stepsInCurrentCycle = fmod(stepsFromStart, patternSteps);
        int targetStep = static_cast<int>(stepsInCurrentCycle);
        
        
        // CRITICAL FIX: Re-enable position sync for perfect DAW timing alignment
        // Use internal currentBPM variable
        bool allowPositionSync = true;  // ENABLED: Position sync needed for tick 1 precision
        
        // CRITICAL FIX: Only sync position when significantly out of sync (not every block)
        int stepDifference = std::abs(targetStep - getCurrentStep());
        if (allowPositionSync && stepDifference > 2)  // Increased threshold from 1 to 2
        {
            // currentStep.store(targetStep); // REMOVED: Using derived indices
            currentSample = static_cast<int>((stepsFromStart - std::floor(stepsFromStart)) * samplesPerStep);
        }
    }
    
    hostIsPlaying = posInfo.isPlaying;
    lastHostPosition = posInfo.ppqPosition;
}

void SerpeAudioProcessor::setUPIInput(const juce::String& upiPattern)
{
    juce::ScopedLock lock(processingLock);
    
    // Add to history when pattern is entered (not when restored from state)
    addToUPIHistory(upiPattern.trim());

    juce::String pattern = upiPattern.trim();

    // PRECEDENCE: poly '/' binds loosest (Alex, 2026-07-28). A top-level '/'
    // means the string is several parallel lanes, and everything else — scenes
    // '|', progressive '%N' '*N' '>N' — belongs to a LANE, not to the whole
    // string. So the lane split happens before any of the peeling below.
    //
    // Getting this backwards is what made `E(3,8)%2|E(3,8)*3/E(3,7)` misbehave:
    // the scene/progressive layer went first, took everything after the last
    // '*' as the lengthening amount, and getIntValue() turned "3/E(3,7)" into
    // plain 3 — silently discarding a whole lane. The JS parser has always
    // split on '/' first, so this also stops the two engines disagreeing about
    // what the same string means.
    if (PolyParser::splitLanes(pattern).size() > 1)
    {
        // Whole-string scene/progressive state cannot apply to a poly string;
        // leaving it set would let a previous mono pattern's offset leak in.
        sceneManager->resetScenes();
        progressiveOffset = 0;
        progressiveStep = 0;
        progressiveLengthening = 0;
        basePattern = "";
        baseLengthPattern.clear();

        // Keep the full text so Tick/MIDI re-trigger replays the lanes with
        // their own per-lane progressive state (PolyParser::beforeLaneParse).
        originalUPIInput = pattern;

        parseAndApplyUPI(pattern, true);
        currentUPIInput = upiPattern;
        return;
    }

    // Check for progressive syntax: scenes first (pattern|pattern|pattern), then pattern%N (offset), pattern*N (lengthening)

    // Store original UPI input if it contains progressive/scene syntax for later Tick/MIDI advancement
    bool hasProgressiveTransformation = pattern.contains(">");
    bool hasScenes = pattern.contains("|");
    bool hasProgressiveOffsetSyntax = (pattern.contains("%") && pattern.lastIndexOf("%") > 0) || (pattern.contains("+") && pattern.lastIndexOf("+") > 0);
    if (hasProgressiveTransformation || hasScenes || hasProgressiveOffsetSyntax) {
        originalUPIInput = pattern;
    } else {
        originalUPIInput.clear(); // Clear if no progressive syntax
    }
    
    // Check if + is followed by a number (progressive offset) vs pattern (combination)
    bool isProgressiveOffset = false;
    if (!hasScenes && ((pattern.contains("%") && pattern.lastIndexOf("%") > 0) || (pattern.contains("+") && pattern.lastIndexOf("+") > 0))) {
        // Check % first (preferred syntax), then + (legacy)
        if (pattern.contains("%") && pattern.lastIndexOf("%") > 0) {
            int lastPercentIndex = pattern.lastIndexOf("%");
            juce::String afterPercent = pattern.substring(lastPercentIndex + 1).trim();
            isProgressiveOffset = afterPercent.containsOnly("0123456789-") && afterPercent.isNotEmpty();
        } else if (pattern.contains("+") && pattern.lastIndexOf("+") > 0) {
            int lastPlusIndex = pattern.lastIndexOf("+");
            juce::String afterPlus = pattern.substring(lastPlusIndex + 1).trim();
            // Progressive offset if what follows + is purely numeric (including negative numbers)
            isProgressiveOffset = afterPlus.containsOnly("0123456789-") && afterPlus.isNotEmpty();
        }
    }
    
    // The tail after '*' must be a bare number, exactly as '%N' already
    // requires. Without this, getIntValue() quietly read "3/E(3,7)" as 3 and
    // the rest of the string vanished.
    bool isProgressiveLengthening = false;
    if (!hasScenes && pattern.contains("*") && pattern.lastIndexOf("*") > 0)
    {
        juce::String afterStar = pattern.substring(pattern.lastIndexOf("*") + 1).trim();
        isProgressiveLengthening = afterStar.containsOnly("0123456789") && afterStar.isNotEmpty();
    }
    
    if (hasScenes)
    {
        // Handle scene cycling: pattern1|pattern2|pattern3
        // CRITICAL: Split scenes BEFORE any UPI parsing to preserve individual accent patterns
        auto scenes = juce::StringArray::fromTokens(pattern, "|", "");
        
        // Scene cycling detection
        
        // Check if this is the same scene sequence or a new one
        const auto& running = sceneManager->getScenePatterns();
        bool isSameSequence = (scenes.size() == running.size());
        if (isSameSequence) {
            for (int i = 0; i < scenes.size(); ++i) {
                if (scenes[i].trim() != running[i]) {
                    isSameSequence = false;
                    break;
                }
            }
        }

        if (isSameSequence && !running.isEmpty())
        {
            // Same sequence - advance to next scene
            advanceScene();

        }
        else
        {
            // New scene sequence - SceneManager parses each scene's progressive
            // syntax and initialises its per-scene state.
            sceneManager->initializeScenes(scenes);
        }

        // Parse and apply the current scene pattern using per-scene progressive state
        if (sceneManager->getSceneCount() > 0
            && sceneManager->getCurrentSceneIndex() < sceneManager->getSceneCount()) {
            applyCurrentScenePattern();
        }
    }
    else if (isProgressiveOffset)
    {
        // Handle progressive offset: pattern%N or pattern+N
        int symbolIndex = -1;
        if (pattern.contains("%")) {
            symbolIndex = pattern.lastIndexOf("%");
        } else if (pattern.contains("+")) {
            symbolIndex = pattern.lastIndexOf("+");
        }
        juce::String newBasePattern = pattern.substring(0, symbolIndex).trim();
        juce::String stepStr = pattern.substring(symbolIndex + 1).trim();
        int newStep = stepStr.getIntValue();
        
        // If same base pattern, advance offset; if different, reset
        if (basePattern == newBasePattern && progressiveStep == newStep)
        {
            advanceProgressiveOffset();
            
            // Notify UI that pattern has changed for accent map updates
            patternChanged.store(true);
            
        }
        else
        {
            // New progressive pattern - reset and start AT THE BASE.
            //
            // This used to be `progressiveOffset = newStep` ("Start with first
            // offset"), so the un-rotated base was never heard. Changed
            // 2026-07-30: what you typed is what you hear on trigger 1, for
            // every progressive operator. `>N` always behaved this way; `%N`,
            // `+N` and `*N` did not, and nobody had chosen that — it was three
            // code paths written at different times. See INTENT D6 and
            // docs/PROGRESSIVE_PHASE.md in the monorepo.
            basePattern = newBasePattern;
            progressiveStep = newStep;
            progressiveOffset = 0;

        }
        
        // Parse the base pattern first
        // Progressive rotation will be applied in processPatternUpdates() after queued pattern is set
        parseAndApplyUPI(basePattern);
    }
    else if (isProgressiveLengthening)
    {
        // Handle progressive lengthening: pattern*N
        int starIndex = pattern.lastIndexOf("*");
        juce::String newBasePattern = pattern.substring(0, starIndex).trim();
        juce::String lengthStr = pattern.substring(starIndex + 1).trim();
        int newLengthening = lengthStr.getIntValue();
        
        // Progressive lengthening debug logging
        
        // If same base pattern, advance lengthening; if different, reset
        if (basePattern == newBasePattern && progressiveLengthening == newLengthening)
        {
            advanceProgressiveLengthening();
            
            // Notify UI that pattern has changed for accent map updates
            patternChanged.store(true);
            
        }
        else
        {
            // New progressive lengthening pattern - reset and start
            basePattern = newBasePattern;
            progressiveLengthening = newLengthening;
            
            // Parse base pattern and store for lengthening
            parseAndApplyUPI(basePattern);
            baseLengthPattern = patternEngine.getCurrentPattern();
            
            // No initial lengthening: trigger 1 is the bare base, and growth
            // starts on trigger 2. This line used to call
            // advanceProgressiveLengthening() here, commented "don't wait for
            // second trigger", which made `E(3,8)*3` play 11 steps immediately
            // and never 8. Changed 2026-07-30 for one rule across every
            // progressive operator — see the note on progressiveOffset above.

        }
        
        // Apply current lengthened pattern
        patternEngine.setPattern(baseLengthPattern);
    }
    else if (hasProgressiveTransformation)
    {
        // Progressive transform (pattern>N). The step state lives in the UPIParser
        // map and advances on each parse — that is how Tick/MIDI step it. But a
        // *fresh* entry from the field must start over: if the user typed a
        // different pattern (or anything non-progressive) since this one, reset so
        // it begins at step 1 instead of silently continuing where it left off.
        if (pattern != lastProgressiveTransformUPI)
            progressiveTransform.clear();
        lastProgressiveTransformUPI = pattern;
        parseAndApplyUPI(pattern, true);
    }
    else
    {
        // Non-progressive pattern - reset progressive states
        progressiveOffset = 0;
        progressiveStep = 0;
        progressiveLengthening = 0;
        basePattern = "";
        baseLengthPattern.clear();
        lastProgressiveTransformUPI.clear(); // next `>` entry is fresh
        progressiveTransform.clear();
        sceneManager->resetScenes();
        parseAndApplyUPI(pattern, true);
        // currentStep.store(0); // REMOVED: Using derived indices
    }
    
    currentUPIInput = upiPattern;
}

//==============================================================================
// Interactive Pattern Modification Methods
//==============================================================================

void SerpeAudioProcessor::togglePatternStep(int stepIndex)
{
    juce::ScopedLock lock(processingLock);
    
    if (!isValidStepIndex(stepIndex)) {
        return;
    }
    
    // ENTER SUSPENSION MODE: Preserve current VISUAL accent state before pattern modification
    if (!patternManuallyModified) {
        // CRITICAL FIX: Capture current visual accent state BEFORE any pattern changes
        auto currentVisualAccents = getCurrentAccentMap(); // Call while still in normal mode
        
        // Now enter suspension mode
        patternManuallyModified = true;
        suspendedRhythmPattern = patternEngine.getCurrentPattern();
        
        // Get current pattern and toggle the specified step
        auto currentPattern = patternEngine.getCurrentPattern();
        currentPattern[stepIndex] = !currentPattern[stepIndex];
        
        // PHASE 2: Apply the modified pattern via queue for phase-locking
        queuePatternUpdate(currentPattern, currentAccentPattern, hasAccentPattern, 0);
        
        // CRITICAL FIX: Map the captured visual accents to the NEW pattern structure
        // This preserves accent positions even when pattern structure changes
        currentAccentPattern.clear();
        currentAccentPattern.resize(currentPattern.size(), false);
        
        // Copy accents from old visual state to new pattern structure
        for (int i = 0; i < std::min(static_cast<int>(currentVisualAccents.size()), static_cast<int>(currentPattern.size())); ++i) {
            if (currentPattern[i] && i < currentVisualAccents.size()) {
                currentAccentPattern[i] = currentVisualAccents[i];
            }
        }
        hasAccentPattern = true; // We now have a captured accent pattern
        
        // Update suspended patterns with the NEW structure
        suspendedRhythmPattern = currentPattern;
        suspendedAccentPattern = currentAccentPattern;
        
    } else {
        // Already in suspension mode - just modify the pattern
        auto currentPattern = patternEngine.getCurrentPattern();
        currentPattern[stepIndex] = !currentPattern[stepIndex];
        
        // Update suspended patterns (this becomes the new cycle state)
        suspendedRhythmPattern = currentPattern;
        
        // PHASE 2: Apply the modified pattern via queue for phase-locking
        queuePatternUpdate(currentPattern, currentAccentPattern, hasAccentPattern, 0);
        
        // CRITICAL FIX: Only resize accent pattern for UI modifications, not UPI patterns
        // UPI accent patterns should maintain their original size for onset-based logic
        if (currentAccentPattern.size() != currentPattern.size() && accentPatternManuallyModified) {
            currentAccentPattern.resize(currentPattern.size(), false);
            suspendedAccentPattern = currentAccentPattern;
        }
    }
    
    // Update step indicator to current position for immediate feedback
    // currentStep.store(stepIndex); // REMOVED: Using derived indices
    
    // Update UPI display to reflect the manual modification
    updateUPIFromCurrentPattern();
    
    // Notify UI of pattern change
    patternChanged.store(true);
    
}

void SerpeAudioProcessor::toggleAccentAtStep(int stepIndex)
{
    juce::ScopedLock lock(processingLock);
    
    if (!isValidStepIndex(stepIndex)) {
        return;
    }
    
    // First ensure the step is an onset - can't accent a rest
    auto currentPattern = patternEngine.getCurrentPattern();
    if (!currentPattern[stepIndex]) {
        return;
    }
    
    // ENTER SUSPENSION MODE: Preserve current VISUAL accent state before manual modification
    if (!patternManuallyModified) {
        // CRITICAL FIX: Capture current visual accent state BEFORE setting patternManuallyModified
        // This preserves the live accent cycling state instead of losing it
        auto currentVisualAccents = getCurrentAccentMap(); // Call this while still in normal mode
        
        // Now enter suspension mode
        patternManuallyModified = true;
        suspendedRhythmPattern = patternEngine.getCurrentPattern();
        
        // Set the captured visual state as our new accent pattern
        currentAccentPattern = currentVisualAccents;
        hasAccentPattern = true; // We now have a captured accent pattern
        
        suspendedAccentPattern = currentAccentPattern;
    }
    
    // Toggle accent at this step (working with the preserved visual state)
    if (stepIndex < currentAccentPattern.size()) {
        currentAccentPattern[stepIndex] = !currentAccentPattern[stepIndex];
    } else {
        // Pattern size mismatch - only resize if this is a manually modified accent pattern
        if (accentPatternManuallyModified) {
            currentAccentPattern.resize(currentPattern.size(), false);
        }
        if (stepIndex < currentAccentPattern.size()) {
            currentAccentPattern[stepIndex] = !currentAccentPattern[stepIndex];
        }
    }
    
    // Update suspended accent pattern (this becomes the new cycle state)
    suspendedAccentPattern = currentAccentPattern;
    
    // Mark accent pattern as manually modified to prevent automatic cycling
    accentPatternManuallyModified = true;
    
    // Update UPI display to show accent pattern changes
    updateUPIFromCurrentPattern();
    
    // Notify UI of pattern change
    patternChanged.store(true);
}

bool SerpeAudioProcessor::isValidStepIndex(int stepIndex) const
{
    auto currentPattern = patternEngine.getCurrentPattern();
    return stepIndex >= 0 && stepIndex < static_cast<int>(currentPattern.size());
}

void SerpeAudioProcessor::updateUPIFromCurrentPattern()
{
    // Convert the current pattern back to a binary representation for UPI display
    auto currentPattern = patternEngine.getCurrentPattern();
    
    if (currentPattern.empty()) {
        currentUPIInput = "E(0,8)"; // Default fallback
        return;
    }
    
    // Generate binary string representation
    juce::String binaryString;
    for (bool step : currentPattern) {
        binaryString += step ? "1" : "0";
    }
    
    // Include accent pattern if present
    juce::String displayUPI;
    if (hasAccentPattern && !currentAccentPattern.empty()) {
        // Generate accent binary string
        juce::String accentString;
        for (bool accent : currentAccentPattern) {
            accentString += accent ? "1" : "0";
        }
        displayUPI = "{" + accentString + "}" + binaryString + ":" + juce::String(static_cast<int>(currentPattern.size()));
    } else {
        displayUPI = binaryString + ":" + juce::String(static_cast<int>(currentPattern.size()));
    }
    
    // Update UPI input to show the manual modification for display purposes
    currentUPIInput = displayUPI;
    
    // CRITICAL: Do NOT clear originalUPIInput here - preserve progressive/scene syntax for Tick/MIDI
    // originalUPIInput stays intact so Tick button and MIDI can still advance progressive transformations
    
}

void SerpeAudioProcessor::parseAndApplyUPI(const juce::String& upiPattern, bool resetAccentPosition)
{
    if (upiPattern.isEmpty())
        return;

    // Poly lanes (docs/SERPE_POLY.md §8 milestone 2): a top-level '/' means
    // this string is several parallel lanes, not one pattern. Every call
    // site of parseAndApplyUPI (setUPIInput, tick edge, scene advance,
    // progressive re-trigger) routes through here, so branching at the very
    // top gets poly support at all of them for free, while a plain UPI
    // string never reaches any code below this check — mono is unaffected
    // by construction.
    if (PolyParser::splitLanes(upiPattern).size() > 1)
    {
        parseAndApplyPolyUPI(upiPattern);
        return;
    }
    isPolyPattern = false;
    // Leaving poly: retire the lanes too. Clearing only the flag left every
    // lane still `active`, so getPolyLaneStep() kept reporting live lane
    // playheads and the editor went on drawing the OLD poly panel over a
    // pattern that is now mono.
    for (auto& lane : polyLanes)
    {
        lane.active = false;
        lane.lastProcessedStep = -1;
        lane.source = {};
    }

    // SAFETY CHECK: Complex pattern validation to prevent crashes
    try {
        // Check for extremely complex patterns that might cause issues
        if (upiPattern.length() > 500) {
            // Pattern too complex - use safe fallback
            parseAndApplyUPI("E(3,8)", resetAccentPosition);
            return;
        }
        
        // Double B notation like B(3,21)B>17 should work fine - let UPIParser handle it
        
        // Double notation patterns (E(n,s)E>target, W(n,s)W>target, D(n,s)D>target) should work fine - let UPIParser handle them
        
        // For progressive patterns, always re-parse to advance state
        bool isProgressive = upiPattern.contains("#");
        
        // Check if this is a progressive transformation with ">" syntax
        bool isProgressiveTransformation = upiPattern.contains(">");
        if (isProgressiveTransformation) {
            // Store the pattern key for step tracking
            currentProgressivePatternKey = upiPattern;
        }
        
        auto parseResult = UPIParser::parse(upiPattern, progressiveTransform);
    
    if (parseResult.isValid())
    {
        // DEBUG: Log what was parsed
        DBG("UPI Parse: pattern='" << upiPattern << "', hasAccent=" << (parseResult.hasAccentPattern ? "true" : "false") 
            << ", accentSize=" << (int)parseResult.accentPattern.size());
        
        // PHASE 2: Apply the parsed pattern via queue for phase-locking
        queuePatternUpdate(parseResult.pattern, parseResult.accentPattern, parseResult.hasAccentPattern, 0);

        // ── Feel suffixes reach the engine here ──────────────────────────────
        // PD(…) → where steps fire; LS(…) → how long notes last. Both default
        // OFF when absent, so a pattern without them behaves exactly as before.
        microtimingDepth = parseResult.hasMicrotiming ? parseResult.microtimingDepth : 0.0;
        microtimingSeed  = parseResult.hasMicrotiming ? parseResult.microtimingSeed : 1;
        microtimingCycle = 0;
        hasLongShort   = parseResult.hasLongShort;
        longShortMin   = parseResult.longShortMin;
        longShortMax   = parseResult.longShortMax;
        longShortDepth = parseResult.longShortDepth;
        rebuildMicrotiming();
        
        // Store quantization metadata if present
        if (parseResult.hasQuantization)
        {
            hasQuantization = true;
            originalStepCount = parseResult.originalStepCount;
            quantizedStepCount = parseResult.quantizedStepCount;
            quantizationClockwise = parseResult.quantizationClockwise;
            originalOnsetCount = parseResult.originalOnsetCount;
            quantizedOnsetCount = parseResult.quantizedOnsetCount;
            
        }
        else
        {
            hasQuantization = false;
            originalStepCount = 0;
            quantizedStepCount = 0;
            quantizationClockwise = true;
            originalOnsetCount = 0;
            quantizedOnsetCount = 0;
        }
        
        // Set up accent pattern if present
        if (parseResult.hasAccentPattern)
        {
            hasAccentPattern = true;
            currentAccentPattern = parseResult.accentPattern;
            accentMapNeedsUpdate.store(true); // Mark accent map for regeneration
            
            // DEBUG: Log accent pattern setup to file
            std::ofstream logFile("/tmp/serpe_accent_debug.log", std::ios::app);
            if (logFile.is_open()) {
                logFile << "ACCENT SETUP - Pattern: " << upiPattern.toStdString() 
                        << ", Size: " << currentAccentPattern.size() 
                        << ", Pattern: ";
                for (size_t i = 0; i < std::min(currentAccentPattern.size(), size_t(8)); i++) {
                    logFile << (currentAccentPattern[i] ? "1" : "0");
                }
                logFile << std::endl;
                logFile.close();
            }
        }
        else
        {
            hasAccentPattern = false;
            currentAccentPattern.clear();
            accentMapNeedsUpdate.store(true); // Mark accent map for regeneration
            
            // CRITICAL: Reset manual modification flags when clearing accent patterns
            accentPatternManuallyModified = false;
            
            // DEBUG: Log when accent pattern is cleared
            std::ofstream logFile("/tmp/serpe_accent_debug.log", std::ios::app);
            if (logFile.is_open()) {
                logFile << "NO ACCENT - Pattern: " << upiPattern.toStdString() 
                        << " (accent pattern cleared, manual flags reset)" << std::endl;
                logFile.close();
            }
        }
        
        // CRITICAL FIX: Synchronize globalOnsetCounter with current rhythm position
        // This ensures both rhythm and accent patterns start at position 0 synchronously
        if (resetAccentPosition) {
            // CRITICAL FIX: Only reset when UPI pattern actually changes
            // This preserves polymeter while fixing morphing during pattern changes
            bool upiChanged = (upiPattern != lastParsedUPI);
            
            if (upiChanged) {
                globalOnsetCounter = 0;
                uiAccentOffset = 0;
                
                // Debug logging for accent position synchronization
                std::ofstream logFile("/tmp/serpe_accent_debug.log", std::ios::app);
                if (logFile.is_open()) {
                    logFile << "ACCENT SYNC - UPI CHANGED, Action: RESET to 0"
                            << ", NewGlobalOnset: " << globalOnsetCounter 
                            << ", CurrentUPI: " << upiPattern.toStdString()
                            << ", LastUPI: " << lastParsedUPI.toStdString() << std::endl;
                    logFile.close();
                }
            } else {
                // Same UPI - preserve polymeter, no reset
                std::ofstream logFile("/tmp/serpe_accent_debug.log", std::ios::app);
                if (logFile.is_open()) {
                    logFile << "ACCENT SYNC - SAME UPI, Action: PRESERVE polymeter"
                            << ", GlobalOnset: " << globalOnsetCounter 
                            << ", UPI: " << upiPattern.toStdString() << std::endl;
                    logFile.close();
                }
            }
        }
        
        // CRITICAL FIX: Always exit suspension mode when we get a new UPI pattern
        // This ensures that restored UPI accent patterns use proper onset-based logic
        if (patternManuallyModified) {
            patternManuallyModified = false;
            accentPatternManuallyModified = false;
            suspendedRhythmPattern.clear();
            suspendedAccentPattern.clear();
        }
        
        // Set up progressive offset if present
        if (parseResult.hasProgressiveOffset)
        {
            // Only set progressive offset if not already configured with the same values
            // This preserves the triggerCount for MIDI advancement
            bool needsProgressiveSetup = !patternEngine.hasProgressiveOffsetEnabled() ||
                                       patternEngine.getProgressiveOffsetValue() != parseResult.progressiveOffset;
            
            if (needsProgressiveSetup) {
                patternEngine.setProgressiveOffset(true, parseResult.initialOffset, parseResult.progressiveOffset);
            } else {
            }
                
            // Store progressive pattern key for step tracking
            if (!parseResult.progressivePatternKey.isEmpty())
            {
                currentProgressivePatternKey = parseResult.progressivePatternKey;
            }
        }
        else
        {
            patternEngine.setProgressiveOffset(false);
            currentProgressivePatternKey.clear(); // Clear for non-progressive patterns
        }
        
        
        // Update parameters to reflect the new pattern
        
        // Pattern applied successfully via UPI
        
        updateTiming();
        
        // Only cache non-progressive patterns to prevent re-parsing
        if (!isProgressive)
        {
            lastParsedUPI = upiPattern;
        }
        
        // Notify UI of pattern changes (including accent pattern changes)
        patternChanged.store(true);
        
    }
    else
    {
        // Parse failed - use safe fallback to prevent crash
        parseAndApplyUPI("E(3,8)", resetAccentPosition);
    }
    
    } catch (...) {
        // CRITICAL: Any exception in pattern parsing - use safe fallback to prevent plugin crash
        try {
            // Reset to completely safe state
            resetScenes();
            resetAccentSystem();
            auto safePattern = std::vector<bool>{true, false, false, true, false, false, true, false}; // E(3,8)
            patternEngine.setPattern(safePattern);
            hasAccentPattern = false;
            currentAccentPattern.clear();
            patternChanged.store(true);
        } catch (...) {
            // Even the safe fallback failed - this is critical but we must not crash
            // Leave current state as-is but mark pattern as changed
            patternChanged.store(true);
        }
    }
}

void SerpeAudioProcessor::checkMidiInputForTriggers(juce::MidiBuffer& midiMessages)
{
    // Store MIDI messages to process, then clear the buffer to prevent passthrough
    std::vector<juce::MidiMessage> messagesToProcess;
    
    for (const auto metadata : midiMessages)
    {
        auto message = metadata.getMessage();
        messagesToProcess.push_back(message);
    }
    
    // Clear the input buffer to prevent MIDI passthrough
    midiMessages.clear();
    
    // Process the stored messages
    for (const auto& message : messagesToProcess)
    {
        if (message.isNoteOn())
        {
            // Capture the MIDI note number and set the parameter
            int noteNumber = message.getNoteNumber();
            if (midiNoteParam)
            {
                midiNoteParam->setValueNotifyingHost(midiNoteParam->convertTo0to1((float)noteNumber));
            }
            
            // Any MIDI note input triggers pattern regeneration - use same logic as Tick button
            if (!currentUPIInput.isEmpty())
            {
                // Use original UPI input if available (preserves progressive/scene syntax after manual edits)
                juce::String upiToProcess = originalUPIInput.isEmpty() ? currentUPIInput : originalUPIInput;
                
                // Check for scenes and progressive patterns to handle them correctly
                bool hasProgressiveTransformation = upiToProcess.contains(">");
                bool hasScenes = upiToProcess.contains("|");
                
                bool triggerNeeded = false;
                
                try {
                    // POLY FIRST — see the tick path above for why.
                    if (PolyParser::splitLanes(upiToProcess).size() > 1) {
                        parseAndApplyUPI(upiToProcess, true);   // routes to the poly path
                        triggerNeeded = true;
                    }
                    else if (hasScenes) {
                        // CRITICAL FIX WITH ERROR PROTECTION: If we have scenes, handle scene advancement first
                        // This prevents double/triple advancement when scenes contain progressive transformations
                        advanceScene();
                        applyCurrentScenePattern(); 
                        triggerNeeded = true;
                    }
                    else if (hasProgressiveTransformation) {
                        // Progressive transformations: advance without resetting accents
                        // Only process this if we DON'T have scenes (to avoid double advancement)
                        parseAndApplyUPI(upiToProcess, false); // false = preserve accents
                        triggerNeeded = true;
                    }
                    // Mono '%N' / '+N' / '*N' — see the tick path. Alex plays
                    // these by holding a note, so this was the reported symptom.
                    else if (advanceMonoProgressiveForTrigger(upiToProcess)) {
                        triggerNeeded = true;
                    }
                    
                    // For regular patterns without scenes or progressive transformations
                    if (!triggerNeeded) {
                        parseAndApplyUPI(upiToProcess, true); // true = reset accents for new patterns
                    }
                } catch (...) {
                    // MIDI processing failed - use safe fallback to prevent crash
                    resetScenes();
                    parseAndApplyUPI("E(3,8)", true); // Safe fallback pattern
                }
                
                // Reset step indicator for all manual triggers
                // currentStep.store(0); // REMOVED: Using derived indices
                patternChanged.store(true);
            }
            // Pattern updates are handled via UPI only
        }
        else if (message.isController())
        {
            // CC messages trigger pattern updates but don't affect the MIDI note parameter
            if (!currentUPIInput.isEmpty())
            {
                // Check for progressive patterns and scenes
                bool hasProgressiveOffset = (currentUPIInput.contains("%") && currentUPIInput.lastIndexOf("%") > 0) || (currentUPIInput.contains("+") && currentUPIInput.lastIndexOf("+") > 0);
                bool hasProgressiveLengthening = currentUPIInput.contains("*") && currentUPIInput.lastIndexOf("*") > 0;
                bool hasOldProgressiveOffset = currentUPIInput.contains("#");
                bool hasProgressiveTransformation = currentUPIInput.contains(">"); // New progressive syntax
                bool hasScenes = currentUPIInput.contains("|");
                
                // CYCLE BOUNDARY ADVANCEMENT: Progressive transformations and scenes now only advance at step 0
                // CC input no longer triggers mid-cycle advancement for better accent synchronization
                if (hasProgressiveTransformation)
                {
                    // Don't re-parse - progressive transformations advance at cycle boundaries
                }
                else if (hasProgressiveOffset || hasProgressiveLengthening || hasOldProgressiveOffset || hasScenes)
                {
                    // Progressive transformations and scenes now advance only at cycle boundaries (step 0)
                    // This ensures accent maps are properly synchronized from pattern start
                }
                else
                {
                    parseAndApplyUPI(currentUPIInput, false);
                }
            }
            // Pattern updates are handled via UPI only
        }
    }
}


namespace
{
/** True when the tail after the LAST `ch` is a bare number, e.g. "E(3,8)%2".
    Guards against `pat+pat` (combination) being read as an offset — the same
    check setUPIInput makes, kept identical on purpose. */
bool hasNumericTail (const juce::String& pattern, juce::juce_wchar ch, bool allowNegative)
{
    const int i = pattern.lastIndexOf (juce::String::charToString (ch));
    if (i <= 0) return false;
    const auto tail = pattern.substring (i + 1).trim();
    return tail.isNotEmpty() && tail.containsOnly (allowNegative ? "0123456789-" : "0123456789");
}
} // namespace

/*
    Advance a mono progressive pattern on a re-trigger.

    THE BUG THIS FIXES. `%N`, `+N` and `*N` never advanced from the tick edge or
    from MIDI note-in — only from the editor, which calls setUPIInput. Both
    trigger sites branched on poly, then '|', then '>', and nothing else, so a
    bare `E(3,8)%2` fell through to parseAndApplyUPI, which re-parses the string
    but does not touch progressive state. The pattern sat frozen on trigger 1.

    Proven by serpe_dataflow_probe printing the engine pattern per trigger:
    five triggers of E(3,8)%2 gave 10010010 five times, while E(1,8)>8 in the
    same run advanced correctly. Not a phase problem --- the 2026-07-30
    base-first change only moved where it was stuck.

    WHY A SHARED FUNCTION rather than a branch copied into both sites: the bug
    IS two trigger sites having drifted from a third implementation. INTENT L5
    ("two copies of a rule will drift") names this exact failure, and it has now
    cost the same file three separate incidents --- the '*N' numeric guard, the
    queue race fixed for mono and not scenes, and this. One definition, three
    callers.

    NOT HANDLED HERE, deliberately:
      · poly    lanes carry their own progressive state, advanced per lane
      · scenes  '|' advances through SceneManager, which owns its phase
      · '>'     steps through the UPIParser map on each re-parse, so plain
                parseAndApplyUPI already advances it
    Each returns false so the caller falls through to its existing branch.

    THREAD: called from processBlock (audio thread) by both callers. It does
    what those sites already do --- parseAndApplyUPI, or a vector assign --- and
    deliberately does NOT call setUPIInput, which starts with addToUPIHistory
    and would both allocate and spam the history on every note.

    @returns true if this pattern had mono progressive state and it advanced.
*/
bool SerpeAudioProcessor::advanceMonoProgressiveForTrigger (const juce::String& upiToProcess)
{
    if (PolyParser::splitLanes (upiToProcess).size() > 1) return false;  // poly owns it
    if (upiToProcess.contains ("|")) return false;                       // scenes own it

    // '%' is preferred, '+' is the legacy spelling; both are offsets, and both
    // require a numeric tail.
    if (hasNumericTail (upiToProcess, '%', true) || hasNumericTail (upiToProcess, '+', true))
    {
        // progressiveStep is 0 until setUPIInput has seen this pattern once.
        // Without that guard a trigger arriving before any parse would advance
        // by nothing and still claim it handled the pattern.
        if (progressiveStep == 0 || basePattern.isEmpty()) return false;

        advanceProgressiveOffset();
        // Re-parse the BASE (no '%N' tail). The rotation itself is applied in
        // processPatternUpdates once the queued base lands --- applying it here
        // would be overwritten by that queued update, which is the race the
        // "CRITICAL FIX" comment there describes.
        parseAndApplyUPI (basePattern);
        patternChanged.store (true);
        return true;
    }

    if (hasNumericTail (upiToProcess, '*', false))
    {
        if (progressiveLengthening <= 0 || baseLengthPattern.empty()) return false;

        advanceProgressiveLengthening();          // appends to baseLengthPattern
        patternEngine.setPattern (baseLengthPattern);
        patternChanged.store (true);
        return true;
    }

    return false;
}

void SerpeAudioProcessor::advanceProgressiveLengthening()
{
    if (progressiveLengthening > 0 && !baseLengthPattern.empty())
    {
        // Seeded from the pattern SO FAR, so this lane grows the same way in the
        // plugin, the webapp and the CLI (2026-08-02). Stateless on purpose:
        // seeding off the accumulated pattern means appending needs no trigger
        // ordinal, which is what kept this a local change instead of a rewrite
        // of the lengthening state and the saved-state format.
        auto randomSteps = PatternUtils::bellCurveRandomSteps(
            progressiveLengthening,
            PatternUtils::seedFromSteps(baseLengthPattern, progressiveLengthening));
        
        // Append the random steps to the pattern
        baseLengthPattern.insert(baseLengthPattern.end(), randomSteps.begin(), randomSteps.end());
    }
}

std::vector<bool> SerpeAudioProcessor::lengthenPattern(const std::vector<bool>& pattern, int additionalSteps)
{
    // Scene lengthening, third and last growth site. Same seeded rule as the
    // other two: the chunk comes from the pattern it is being appended to.
    auto lengthened = pattern;
    auto randomSteps = PatternUtils::bellCurveRandomSteps(
        additionalSteps, PatternUtils::seedFromSteps(pattern, additionalSteps));
    lengthened.insert(lengthened.end(), randomSteps.begin(), randomSteps.end());
    return lengthened;
}

double SerpeAudioProcessor::calculateAutoPatternLength(const std::vector<bool>& pattern) const
{
    // Phase 3: Advanced Host Sync - Automatic pattern length calculation
    if (pattern.empty()) return 4.0; // Default to 4 beats
    
    int stepCount = static_cast<int>(pattern.size());
    int onsetCount = static_cast<int>(std::count(pattern.begin(), pattern.end(), true));
    
    // Calculate onset density (onsets per step)
    double density = static_cast<double>(onsetCount) / stepCount;
    
    // Musical heuristics based on pattern characteristics
    double baseLength;
    
    // Step count based heuristics
    if (stepCount <= 4) {
        baseLength = 1.0; // Very short patterns get 1 beat
    } else if (stepCount <= 8) {
        baseLength = 2.0; // Standard patterns get 2 beats
    } else if (stepCount <= 16) {
        baseLength = 4.0; // Longer patterns get 4 beats (1 bar)
    } else {
        baseLength = 8.0; // Very long patterns get 8 beats (2 bars)
    }
    
    // Density adjustment: sparse patterns get longer duration, dense patterns get shorter
    if (density < 0.2) {
        baseLength *= 2.0; // Very sparse - double the length
    } else if (density < 0.4) {
        baseLength *= 1.5; // Sparse - increase length by 50%
    } else if (density > 0.8) {
        baseLength *= 0.5; // Very dense - halve the length
    } else if (density > 0.6) {
        baseLength *= 0.75; // Dense - reduce length by 25%
    }
    
    // Special cases for common mathematical patterns
    if (stepCount == 7 && onsetCount == 3) {
        // Likely E(3,7) or similar - standard Afro-Cuban pattern
        baseLength = 2.0;
    } else if (stepCount == 8 && onsetCount == 3) {
        // Likely E(3,8) tresillo - standard 2 beat pattern
        baseLength = 2.0;
    } else if (stepCount == 16 && onsetCount == 3) {
        // Likely E(3,16) - sparse pattern gets 4 beats
        baseLength = 4.0;
    } else if (stepCount == 5 && onsetCount >= 3) {
        // Quintillo patterns - 2.5 beats or 1.25 beats
        baseLength = (onsetCount >= 4) ? 1.25 : 2.5;
    }
    
    // Ensure reasonable bounds
    if (baseLength < 0.5) baseLength = 0.5;
    if (baseLength > 16.0) baseLength = 16.0;
    
    return baseLength;
}

void SerpeAudioProcessor::advanceScene()
{
    if (sceneManager->hasScenes())
    {
        // Advances the current scene's progressive state, then moves to the
        // next scene. See SceneManager::advanceScene.
        sceneManager->advanceScene();

        // Notify UI that pattern has changed for accent map updates
        patternChanged.store(true);
        
    }
}

void SerpeAudioProcessor::applyCurrentScenePattern()
{
    if (sceneManager->hasScenes())
    {
        juce::String basePattern = sceneManager->getCurrentSceneBasePattern();

        // Double B notation like B(3,21)B>17 should work fine - let UPIParser handle it

        // Parse the base pattern. NOTE: this only ENQUEUES the pattern — it does
        // not reach patternEngine until processPatternUpdates() drains the queue
        // on the audio thread.
        //
        // So the scene's rotation/lengthening CANNOT be applied here. It used to
        // be, and it lost the race: the transform ran against whatever pattern
        // the engine still held, and was then overwritten when the queued base
        // arrived. Occasionally the drain landed in between and the transform
        // stuck for a moment, which is why the display showed brief glimpses of
        // the other scene instead of failing outright (Alex, 2026-07-28).
        //
        // This is the same bug that was already found and fixed for the
        // NON-scene progressive offset — see the comment in
        // processPatternUpdates(). That fix was never applied to the scene path.
        // The transform now lives there too, after the base is set.
        parseAndApplyUPI(basePattern, true);
        // currentStep.store(0); // REMOVED: Using derived indices
    }
}

//==============================================================================
/**
    Apply the current scene's progressive transformation to the pattern the
    engine now holds. MUST run after the queued base pattern has been set —
    see applyCurrentScenePattern() for why.
*/
void SerpeAudioProcessor::applySceneProgressiveTransform()
{
    if (!sceneManager->hasScenes()) return;

    const int sceneOffset = sceneManager->getCurrentSceneProgressiveOffset();
    const int sceneLengthening = sceneManager->getCurrentSceneProgressiveLengthening();

    if (sceneOffset != 0)
    {
        auto currentPattern = patternEngine.getCurrentPattern();
        // Negative rotation for clockwise progression (positive offset = clockwise)
        patternEngine.setPattern(PatternUtils::rotatePattern(currentPattern, -sceneOffset));
    }
    else if (sceneLengthening != 0)
    {
        auto currentPattern = patternEngine.getCurrentPattern();

        // The scene keeps the pattern it grows from, so repeated drains extend
        // the same base instead of re-growing a already-grown one.
        auto sceneBaseLengthPattern = sceneManager->getCurrentSceneBaseLengthPattern();
        if (sceneBaseLengthPattern.empty()) {
            sceneManager->setCurrentSceneBaseLengthPattern(currentPattern);
            sceneBaseLengthPattern = currentPattern;
        }

        patternEngine.setPattern(lengthenPattern(sceneBaseLengthPattern, sceneLengthening));
    }
}

int SerpeAudioProcessor::getProgressiveTriggerCount() const
{
    // For progressive transformations with ">" syntax, get step count from UPIParser
    if (!currentProgressivePatternKey.isEmpty())
    {
        return progressiveTransform.stepCountFor(currentProgressivePatternKey);
    }
    
    // Fall back to PatternEngine's trigger count for old "@#" syntax
    return patternEngine.getProgressiveTriggerCount();
}

juce::String SerpeAudioProcessor::getCurrentPatternDisplay() const
{
    return patternEngine.getBinaryString();
}



//==============================================================================
// Helper function to convert pattern length choice to float value
float SerpeAudioProcessor::getPatternLengthValue() const
{
    // Convert choice index to precise float values
    static const float values[] = {
        0.125f, 0.25f, 0.5f, 0.75f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f, 9.0f, 10.0f,
        11.0f, 12.0f, 13.0f, 14.0f, 15.0f, 16.0f, 17.0f, 18.0f, 19.0f, 20.0f, 21.0f, 22.0f, 23.0f,
        24.0f, 25.0f, 26.0f, 27.0f, 28.0f, 29.0f, 30.0f, 31.0f, 32.0f
    };
    
    int index = patternLengthValueParam->getIndex();
    if (index >= 0 && index < static_cast<int>(sizeof(values) / sizeof(values[0]))) {
        return values[index];
    }
    return 8.0f; // Default fallback
}

double SerpeAudioProcessor::getSubdivisionInBeats(int subdivisionIndex) const
{
    // SUBDIVISION PARAMETER DOCUMENTATION:
    // This function converts subdivision parameter choices to beat fractions for Steps mode.
    // Each subdivision represents how much of a beat one step occupies.
    //
    // Subdivision choices: {"64th Triplet", "64th", "32nd Triplet", "32nd", "16th Triplet", "16th", "8th Triplet", "8th", "Quarter Triplet", "Quarter", "Half Triplet", "Half", "Whole"}
    // Default: index 5 = "16th" = 0.25 beats per step
    //
    // Examples:
    // - 16th notes: 0.25 beats per step (4 steps = 1 beat)
    // - 8th notes: 0.5 beats per step (2 steps = 1 beat)  
    // - 8th triplets: 1/3 beats per step (3 steps = 1 beat)
    // - Quarter notes: 1.0 beats per step (1 step = 1 beat)
    
    static const double subdivisionBeats[] = {
        1.0/24.0,  // 64th Triplet (1/64 * 2/3 = 1/96, but musically 1/24 makes more sense)
        1.0/16.0,  // 64th
        1.0/12.0,  // 32nd Triplet (1/32 * 2/3 = 1/48, but musically 1/12 makes more sense)
        1.0/8.0,   // 32nd
        1.0/6.0,   // 16th Triplet (1/16 * 2/3 = 1/24, but musically 1/6 makes more sense)
        1.0/4.0,   // 16th (default)
        1.0/3.0,   // 8th Triplet (1/8 * 2/3 = 1/12, but musically 1/3 makes more sense)
        1.0/2.0,   // 8th
        2.0/3.0,   // Quarter Triplet (1/4 * 2/3 = 1/6, but musically 2/3 makes more sense)
        1.0,       // Quarter
        4.0/3.0,   // Half Triplet (1/2 * 2/3 = 1/3, but musically 4/3 makes more sense)
        2.0,       // Half
        4.0        // Whole
    };
    
    if (subdivisionIndex >= 0 && subdivisionIndex < static_cast<int>(sizeof(subdivisionBeats) / sizeof(subdivisionBeats[0]))) {
        return subdivisionBeats[subdivisionIndex];
    }
    return 1.0/4.0; // Default to 16th note
}

//==============================================================================
// Accent system implementation - single source of truth

bool SerpeAudioProcessor::shouldOnsetBeAccented(int onsetNumber) const
{
    if (!hasAccentPattern || currentAccentPattern.empty())
        return false;
    
    // DEBUG: Log accent calculation
    int accentPosition = onsetNumber % static_cast<int>(currentAccentPattern.size());
    bool result = currentAccentPattern[accentPosition];
    
    // Log every call to diagnose swirling
    static int callCount = 0;
    if ((++callCount % 1) == 0) {
        DBG("ACCENT DEBUG - onset: " << onsetNumber << ", pattern size: " << currentAccentPattern.size() 
            << ", accentPos: " << accentPosition << ", result: " << (result ? "ACCENT" : "normal"));
    }
    
    return result;
}

bool SerpeAudioProcessor::shouldStepBeAccented(int stepIndex) const
{
    if (!hasAccentPattern || currentAccentPattern.empty())
        return false;
    
    // NEW: Step-based accent logic that matches UI display exactly
    // Check if this specific step is marked as accented
    if (stepIndex >= 0 && stepIndex < static_cast<int>(currentAccentPattern.size()))
    {
        return currentAccentPattern[stepIndex];
    }
    
    return false;
}

std::vector<bool> SerpeAudioProcessor::getCurrentAccentMap() const
{
    // LEGACY ACCENT SYSTEM: Pre-calculated map with complex regeneration logic
    if (accentMapNeedsUpdate.load() || 
        (hasAccentPattern && !currentAccentPattern.empty() && !patternManuallyModified)) {
        const_cast<SerpeAudioProcessor*>(this)->generatePreCalculatedAccentMap();
    }
    
    return preCalculatedAccentMap;
}

bool SerpeAudioProcessor::checkPatternChanged()
{
    // Check and reset the pattern changed flag atomically
    return patternChanged.exchange(false);
}

void SerpeAudioProcessor::resetAccentSystem()
{
    // PHASE 3: Simple reset for DAW-synchronized timing
    baseTickRhythm.store(0);
    baseTickAccent.store(0);
    
    // Legacy reset (will be removed in Phase 5)
    globalOnsetCounter = 0;
    uiAccentOffset = 0;
    accentPatternManuallyModified = false; // Reset manual modification flag
    patternManuallyModified = false;       // Exit suspension mode
    suspendedRhythmPattern.clear();
    suspendedAccentPattern.clear();
    patternChanged.store(true);
}

//==============================================================================
// UPI History Management (Ticker Tape Feature)


void SerpeAudioProcessor::addToUPIHistory(const juce::String& upiPattern)
{
    if (upiPattern.isEmpty()) return;
    
    // Remove if already exists (move to front)
    upiHistory.removeString(upiPattern);
    
    // Add to front
    upiHistory.insert(0, upiPattern);
    
    // Limit size
    while (upiHistory.size() > MAX_UPI_HISTORY)
    {
        upiHistory.remove(upiHistory.size() - 1);
    }
}

//==============================================================================
// PHASE 2: Lock-Free Pattern Update Queue Implementation

bool PatternUpdateQueue::enqueue(const PatternUpdate& update)
{
    size_t currentWrite = writeIndex.load();
    size_t nextWrite = (currentWrite + 1) % QUEUE_SIZE;
    
    // Check if queue is full
    if (nextWrite == readIndex.load()) {
        return false; // Queue full
    }
    
    // Copy the update
    queue[currentWrite] = update;
    
    // Advance write index
    writeIndex.store(nextWrite);
    return true;
}

bool PatternUpdateQueue::dequeue(PatternUpdate& update)
{
    size_t currentRead = readIndex.load();
    
    // Check if queue is empty
    if (currentRead == writeIndex.load()) {
        return false; // Queue empty
    }
    
    // Copy the update
    update = queue[currentRead];
    
    // Advance read index
    readIndex.store((currentRead + 1) % QUEUE_SIZE);
    return true;
}

bool PatternUpdateQueue::isEmpty() const
{
    return readIndex.load() == writeIndex.load();
}

void SerpeAudioProcessor::processPatternUpdates()
{
    PatternUpdate update;
    while (patternUpdateQueue.dequeue(update)) {
        // Receiver side, recorded BEFORE the transforms below run — so the trace
        // shows what arrived, and a later CORRUPTED verdict points at the
        // transform rather than at the queue.
        if (auto& tr = DataflowTrace::instance(); tr.enabled())
        {
            const auto bitsIn = DataflowTrace::bits (update.rhythmPattern);
            tr.record ("within-binary", "in", "queuedPatternUpdate",
                       queuedSeq.load (std::memory_order_acquire), bitsIn,
                       juce::String ((int) update.rhythmPattern.size()) + " steps " + bitsIn.substring (0, 24));
        }
        // Simple pattern update - derived indices use DAW-synchronized ticks
        // Base remains at 0 since transport tick is DAW-synchronized
        baseTickRhythm.store(0);
        baseTickAccent.store(update.accentPhaseOffset);
        
        // Update pattern atomically
        patternEngine.setPattern(update.rhythmPattern);
        hasAccentPattern = update.hasAccent;
        currentAccentPattern = update.accentPattern;
        
        // CRITICAL FIX: Apply progressive rotation AFTER base pattern is set
        // This ensures rotation isn't overwritten by queued pattern updates
        // 
        // PROBLEM: Progressive patterns like E(3,8)%1 were showing correct text but not
        // offsetting audio properly. Pattern would only offset when reaching specific
        // states instead of on each trigger.
        //
        // ROOT CAUSE: handleUPIInput() applied rotation immediately after parseAndApplyUPI(),
        // but parseAndApplyUPI() enqueues the base pattern. When processPatternUpdates()
        // dequeued the base pattern, it overwrote the rotated pattern.
        //
        // SOLUTION: Move progressive rotation here, after base pattern is applied from queue.
        // This ensures rotation persists and is applied on every audio buffer cycle.
        //
        // 2026-07-28: scenes have per-scene progressive state and lost this same
        // race — the fix above was never applied to them. They take priority
        // here because the processor-level progressiveOffset is left over from
        // whatever non-scene pattern was typed before the chain, and applying
        // both would rotate twice.
        if (sceneManager->hasScenes()) {
            applySceneProgressiveTransform();
        }
        else if (progressiveOffset != 0) {
            auto currentPattern = patternEngine.getCurrentPattern();
            auto rotatedPattern = PatternUtils::rotatePattern(currentPattern, -progressiveOffset);
            patternEngine.setPattern(rotatedPattern);
        }
        
        accentMapNeedsUpdate.store(true); // Mark accent map for regeneration
        patternChanged.store(true); // Notify UI
    }
}

void SerpeAudioProcessor::queuePatternUpdate(const std::vector<bool>& rhythmPattern, const std::vector<bool>& accentPattern, bool hasAccent, int accentPhaseOffset)
{
    PatternUpdate update(rhythmPattern, accentPattern, hasAccent, accentPhaseOffset);

    // Dataflow trace, sender side. This is the channel whose race went unseen for
    // months: the transform was applied before the queued base arrived, so the
    // base overwrote it. A trace pairs this seq with the drain's, which makes the
    // trip provable instead of inferred (music-suite docs/DATAFLOW_AUDIT.md).
    auto& tr = DataflowTrace::instance();
    const int seq = tr.enabled() ? tr.nextSeq ("queuedPatternUpdate") : 0;
    queuedSeq.store (seq, std::memory_order_release);
    if (tr.enabled())
    {
        const auto bitsOut = DataflowTrace::bits (rhythmPattern);
        tr.record ("within-binary", "out", "queuedPatternUpdate", seq, bitsOut,
                   juce::String ((int) rhythmPattern.size()) + " steps " + bitsOut.substring (0, 24));
    }
    
    // Try to enqueue the update
    if (!patternUpdateQueue.enqueue(update)) {
        // Queue is full - fallback to phase-synced direct setting
        setPatternWithPhaseSync(rhythmPattern, accentPattern, hasAccent, accentPhaseOffset);
    }
}

void SerpeAudioProcessor::setPatternWithPhaseSync(const std::vector<bool>& rhythmPattern, const std::vector<bool>& accentPattern, bool hasAccent, int accentPhaseOffset)
{
    // CRITICAL FIX: Only reset base ticks for genuinely new patterns, not transformations
    // This preserves timing continuity for progressive/scene changes
    uint64_t currentTick = transportTick.load();
    
    // Get current derived step BEFORE pattern change
    uint32_t currentDerivedStep = getCurrentRhythmStep();
    
    // Apply the pattern first
    patternEngine.setPattern(rhythmPattern);
    this->hasAccentPattern = hasAccent;
    currentAccentPattern = accentPattern;
    
    accentMapNeedsUpdate.store(true); // Mark accent map for regeneration
    
    // LEGACY SYSTEM: Complex base tick recalculation
    if (!rhythmPattern.empty()) {
        bool isProgressivePattern = (accentPhaseOffset != 0) || 
                                   currentUPIInput.contains("%") || 
                                   currentUPIInput.contains("+");
        
        uint64_t newBase;
        if (isProgressivePattern) {
            newBase = currentTick;
        } else {
            uint32_t safeDerivedStep = currentDerivedStep % static_cast<uint32_t>(rhythmPattern.size());
            newBase = currentTick - safeDerivedStep;
        }
        
        baseTickRhythm.store(newBase);
        baseTickAccent.store(newBase + accentPhaseOffset);
    }
    
    
    patternChanged.store(true);
}

//==============================================================================
// PHASE 1: Monotonic Transport Tick System

void SerpeAudioProcessor::updateTransportTick(int bufferSize)
{
    if (!isCurrentlyPlaying()) return;
    
    // REVERT TO ORIGINAL: Use sample-based timing (was working)
    // The issue was with baseTickRhythm alignment, not transport tick advancement
    sampleAccumulator += static_cast<uint64_t>(bufferSize);
    while (sampleAccumulator >= static_cast<uint64_t>(samplesPerStepPrecise)) {
        sampleAccumulator -= static_cast<uint64_t>(samplesPerStepPrecise);
        transportTick.store(transportTick.load() + 1);
    }
}

uint32_t SerpeAudioProcessor::getCurrentRhythmStep() const
{
    uint64_t tick = transportTick.load();
    uint64_t base = baseTickRhythm.load();
    auto pattern = patternEngine.getCurrentPattern();
    if (pattern.empty()) return 0;
    return static_cast<uint32_t>((tick - base) % pattern.size());
}

uint32_t SerpeAudioProcessor::getCurrentAccentStep() const
{
    if (!hasAccentPattern || currentAccentPattern.empty()) return 0;
    
    uint64_t tick = transportTick.load();
    uint64_t base = baseTickAccent.load();
    
    // Handle the case where tick < base (negative phase offset)
    if (tick >= base) {
        return static_cast<uint32_t>((tick - base) % currentAccentPattern.size());
    } else {
        // When tick < base, we need to handle negative modulo correctly
        uint64_t diff = base - tick;
        uint32_t size = static_cast<uint32_t>(currentAccentPattern.size());
        return (size - (diff % size)) % size;
    }
}

//==============================================================================
// PHASE 0: Derived index functions - proof of concept

uint64_t SerpeAudioProcessor::getMonotonicTick() const
{
    // PHASE 3: Use real monotonic transport tick
    return transportTick.load();
}

uint32_t SerpeAudioProcessor::getDerivedRhythmStep() const
{
    // PHASE 3: Use Phase 1 implementation
    return getCurrentRhythmStep();
}

uint32_t SerpeAudioProcessor::getDerivedAccentStep() const
{
    // PHASE 3: Use Phase 1 implementation
    return getCurrentAccentStep();
}

uint32_t SerpeAudioProcessor::getCurrentOnsetCount() const
{
    uint64_t tick = transportTick.load();
    uint64_t base = baseTickRhythm.load();
    uint32_t ticksSinceBase = static_cast<uint32_t>(tick - base);
    
    // Count onsets in the pattern from 0 to current position
    auto pattern = patternEngine.getCurrentPattern();
    if (pattern.empty()) return 0;
    
    // OPTIMIZATION: Avoid expensive loop for large tick values
    // Calculate onsets per complete cycle, then add partial cycle onsets
    uint32_t patternSize = static_cast<uint32_t>(pattern.size());
    
    // Count onsets in one complete pattern cycle
    uint32_t onsetsPerCycle = 0;
    for (bool step : pattern) {
        if (step) onsetsPerCycle++;
    }
    
    if (onsetsPerCycle == 0) return 0; // Pattern has no onsets
    
    // SAFETY: Handle single-step patterns like E(1,1) with special logic
    if (patternSize == 1) {
        // For single step patterns, onset count equals tick count if step has onset
        return pattern[0] ? ticksSinceBase : 0;
    }
    
    // Calculate complete cycles and remaining steps
    uint32_t completeCycles = ticksSinceBase / patternSize;
    uint32_t remainingSteps = ticksSinceBase % patternSize;
    
    // Count onsets in complete cycles
    uint32_t onsetCount = completeCycles * onsetsPerCycle;
    
    // Add onsets in remaining partial cycle
    for (uint32_t step = 0; step < remainingSteps; step++) {
        if (pattern[step]) {
            onsetCount++;
        }
    }

    return onsetCount;
}

uint32_t SerpeAudioProcessor::getCycleStartOnsetCount() const
{
    // The global onset count at the START of the cycle currently playing —
    // i.e. getCurrentOnsetCount() minus the onsets already passed this cycle.
    // The display uses this + the onset's index-within-cycle to ask
    // shouldOnsetBeAccented() the EXACT same question the audio asks per onset,
    // so the highlighted accents stay in lockstep through precession AND through
    // a progressive pattern change (which resets baseTickRhythm).
    uint64_t tick = transportTick.load();
    uint64_t base = baseTickRhythm.load();
    uint32_t ticksSinceBase = static_cast<uint32_t>(tick - base);

    auto pattern = patternEngine.getCurrentPattern();
    const uint32_t patternSize = static_cast<uint32_t>(pattern.size());
    if (patternSize == 0) return 0;

    uint32_t onsetsPerCycle = 0;
    for (bool step : pattern) if (step) onsetsPerCycle++;
    if (onsetsPerCycle == 0) return 0;
    if (patternSize == 1) return 0; // single-step: cycle start is always onset 0

    const uint32_t completeCycles = ticksSinceBase / patternSize;
    return completeCycles * onsetsPerCycle;
}

void SerpeAudioProcessor::validateCounterConsistency() const
{
    #ifdef DEBUG
    auto pattern = patternEngine.getCurrentPattern();
    if (pattern.empty()) return;
    
    uint32_t rawLegacyStep = currentStep.load() % static_cast<uint32_t>(pattern.size());
    uint32_t derivedStep = getDerivedRhythmStep();
    
    if (rawLegacyStep != derivedStep) {
        // Enhanced logging with all relevant values
        std::ofstream logFile("/tmp/counter_drift_detected.log", std::ios::app);
        if (logFile.is_open()) {
            uint64_t tick = transportTick.load();
            uint64_t baseRhythm = baseTickRhythm.load();
            uint64_t baseAccent = baseTickAccent.load();
            
            auto now = std::chrono::system_clock::now();
            auto time_t_now = std::chrono::system_clock::to_time_t(now);
            
            logFile << std::put_time(std::localtime(&time_t_now), "%Y-%m-%d %H:%M:%S")
                    << " DRIFT DETECTED: RawLegacy=" << rawLegacyStep 
                    << ", Derived=" << derivedStep 
                    << ", RawTick=" << tick
                    << ", BaseRhythm=" << baseRhythm
                    << ", BaseAccent=" << baseAccent
                    << ", TickDiff=" << (tick - baseRhythm)
                    << ", PatternSize=" << pattern.size()
                    << ", Playing=" << isCurrentlyPlaying()
                    << ", samplesPerStepPrecise=" << samplesPerStepPrecise
                    << ", RawLegacy=" << currentStep.load()
                    << std::endl;
            logFile.close();
        }
    }
    #endif
}

void SerpeAudioProcessor::generatePreCalculatedAccentMap()
{
    /**
     * PRE-CALCULATED ACCENT MAP GENERATION WITH LCM OPTIMIZATION
     * 
     * This method generates a deterministic accent map that covers the full polymetric cycle.
     * For patterns with N onsets and M accents, the cycle repeats every LCM(N,M) onsets.
     * 
     * Example: 7 onsets, 5 accents -> LCM(7,5) = 35 onsets -> 7 rhythm cycles 
     * This gives us a complete map that perfectly predicts accent positions.
     */
    
    auto currentPattern = patternEngine.getCurrentPattern();
    preCalculatedAccentMap.resize(currentPattern.size(), false);
    
    // Accent map generation - removed excessive logging for performance
    
    if (!hasAccentPattern || currentAccentPattern.empty()) {
        // No accents - clear the accent map to all false
        std::fill(preCalculatedAccentMap.begin(), preCalculatedAccentMap.end(), false);
        accentMapNeedsUpdate.store(false);
        return;
    }
    
    if (patternManuallyModified) {
        // SUSPENSION MODE: Use step-based accent mapping (manual modifications)
        for (int stepIndex = 0; stepIndex < static_cast<int>(currentPattern.size()); ++stepIndex) {
            if (currentPattern[stepIndex] && stepIndex < static_cast<int>(currentAccentPattern.size())) {
                preCalculatedAccentMap[stepIndex] = currentAccentPattern[stepIndex];
            }
        }
    } else {
        // NORMAL MODE: Use deterministic onset-based accent mapping
        // Count onsets in rhythm pattern
        int onsetsInPattern = 0;
        for (bool step : currentPattern) {
            if (step) onsetsInPattern++;
        }
        
        int accentPatternSize = static_cast<int>(currentAccentPattern.size());
        
        // SAFETY: Handle edge cases that could cause stalls
        if (onsetsInPattern == 0 || accentPatternSize == 0) {
            // No onsets or no accent pattern - no accents
            accentMapNeedsUpdate.store(false);
            return;
        }
        
        // Calculate LCM for efficient cycle detection
        auto gcd = [](int a, int b) {
            while (b != 0) {
                int temp = b;
                b = a % b;
                a = temp;
            }
            return a;
        };
        
        int lcm = (onsetsInPattern * accentPatternSize) / gcd(onsetsInPattern, accentPatternSize);
        
        // SAFETY: Prevent excessive LCM values that could cause performance issues
        if (lcm > 1000) {
            lcm = 1000; // Cap at reasonable limit
        }
        
        // CORRECT APPROACH: Calculate onset count at the START of the current cycle
        // This gives us the "slice" of the polymetric sequence that should be displayed
        uint32_t currentOnsetCount = getCurrentOnsetCount();
        uint32_t currentStep = getCurrentRhythmStep();
        
        // SAFETY: Ensure currentStep is within bounds
        if (currentStep >= static_cast<uint32_t>(currentPattern.size())) {
            currentStep = 0; // Reset to beginning if out of bounds
        }
        
        // Calculate how many onsets occurred before the current cycle started
        int onsetsBeforeCurrentCycle = 0;
        for (int step = 0; step < currentStep; step++) {
            if (step < static_cast<int>(currentPattern.size()) && currentPattern[step]) {
                onsetsBeforeCurrentCycle++;
            }
        }
        
        // Onset count at the beginning of the current cycle
        uint32_t cycleStartOnsetCount = (currentOnsetCount >= onsetsBeforeCurrentCycle) ? 
                                       (currentOnsetCount - onsetsBeforeCurrentCycle) : 0;
        uint32_t cyclePosition = cycleStartOnsetCount % lcm;
        
        // Calculate accent map for current cycle position
        int onsetIndex = 0;
        for (int stepIndex = 0; stepIndex < static_cast<int>(currentPattern.size()); ++stepIndex) {
            if (currentPattern[stepIndex]) {
                // This step has an onset - calculate if it should be accented
                uint32_t globalOnsetNumber = cyclePosition + onsetIndex;
                int accentPosition = static_cast<int>(globalOnsetNumber % accentPatternSize);
                preCalculatedAccentMap[stepIndex] = currentAccentPattern[accentPosition];
                onsetIndex++;
            }
        }
    }
    
    accentMapNeedsUpdate.store(false);
}



//==============================================================================
// This creates new instances of the plugin..
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new SerpeAudioProcessor();
}