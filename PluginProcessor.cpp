#include "PluginProcessor.h"
#include <cmath>

AutoDeBreathProcessor::AutoDeBreathProcessor()
    : AudioProcessor(BusesProperties()
                     .withInput("Input", juce::AudioChannelSet::stereo(), true)
                     .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      apvts(*this, nullptr, "Parameters", createParameterLayout())
{
}

juce::AudioProcessorValueTreeState::ParameterLayout AutoDeBreathProcessor::createParameterLayout()
{
    std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "thresh", "Threshold (dB)", juce::NormalisableRange<float>(-72.0f, -12.0f, 0.5f), -36.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "reduction", "Reduction (dB)", juce::NormalisableRange<float>(-48.0f, 0.0f, 0.5f), -18.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "attack", "Attack (ms)", juce::NormalisableRange<float>(1.0f, 100.0f, 1.0f), 15.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "release", "Release (ms)", juce::NormalisableRange<float>(20.0f, 400.0f, 1.0f), 120.0f));
    params.push_back(std::make_unique<juce::AudioParameterFloat>(
        "sensitivity", "Breath Sensitivity", juce::NormalisableRange<float>(0.05f, 0.95f, 0.01f), 0.35f));

    return { params.begin(), params.end() };
}

void AutoDeBreathProcessor::prepareToPlay(double sampleRate, int)
{
    currentSampleRate = sampleRate;
    fullEnv = 0.0f;
    bandEnv = 0.0f;
    gainSmooth = 1.0f;
    hpZ = lpZ = prevLp = 0.0f;

    // Lookahead de 15ms para antecipar o corte sem engolir consoantes
    delaySamples = static_cast<int>(0.015 * sampleRate);
    setLatencySamples(delaySamples);

    int numChannels = std::max(2, getTotalNumInputChannels());
    delayBuffer.assign(numChannels, std::vector<float>(delaySamples + 1, 0.0f));
    writePos = 0;
}

void AutoDeBreathProcessor::releaseResources() {}

void AutoDeBreathProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const float threshDb = apvts.getRawParameterValue("thresh")->load();
    const float redDb    = apvts.getRawParameterValue("reduction")->load();
    const float attMs    = apvts.getRawParameterValue("attack")->load();
    const float relMs    = apvts.getRawParameterValue("release")->load();
    const float sens     = apvts.getRawParameterValue("sensitivity")->load();

    const float threshLin = std::pow(10.0f, threshDb / 20.0f);
    const float targetRed = std::pow(10.0f, redDb / 20.0f);

    const float attCoeff = std::exp(-1.0f / (attMs * 0.001f * static_cast<float>(currentSampleRate)));
    const float relCoeff = std::exp(-1.0f / (relMs * 0.001f * static_cast<float>(currentSampleRate)));
    const float envAtt   = std::exp(-1.0f / (0.010f * static_cast<float>(currentSampleRate)));
    const float envRel   = std::exp(-1.0f / (0.080f * static_cast<float>(currentSampleRate)));

    const float hpA = std::exp(-2.0f * juce::MathConstants<float>::pi * 600.0f / static_cast<float>(currentSampleRate));
    const float lpA = 1.0f - std::exp(-2.0f * juce::MathConstants<float>::pi * 3500.0f / static_cast<float>(currentSampleRate));

    const int numSamples = buffer.getNumSamples();
    const int numChannels = buffer.getNumChannels();

    for (int i = 0; i < numSamples; ++i)
    {
        float monoIn = 0.0f;
        for (int ch = 0; ch < numChannels; ++ch)
            monoIn += buffer.getReadPointer(ch)[i];
        monoIn /= static_cast<float>(std::max(1, numChannels));

        // 1. Detecção no sinal presente (sem atraso)
        float absM = std::abs(monoIn);
        fullEnv = (absM > fullEnv) ? (envAtt * fullEnv + (1.0f - envAtt) * absM)
                                   : (envRel * fullEnv + (1.0f - envRel) * absM);

        lpZ += lpA * (monoIn - lpZ);
        hpZ = hpA * (hpZ + lpZ - prevLp);
        prevLp = lpZ;
        float absB = std::abs(hpZ);

        bandEnv = (absB > bandEnv) ? (envAtt * bandEnv + (1.0f - envAtt) * absB)
                                   : (envRel * bandEnv + (1.0f - envRel) * absB);

        float ratio = bandEnv / (fullEnv + 1e-6f);
        bool isBreath = (fullEnv > threshLin * 0.25f) &&
                        (fullEnv < threshLin * 2.2f) &&
                        (ratio > sens);

        float desiredGain = isBreath ? targetRed : 1.0f;
        float coeff = (desiredGain < gainSmooth) ? attCoeff : relCoeff;
        gainSmooth = coeff * gainSmooth + (1.0f - coeff) * desiredGain;

        // 2. Aplica ganho no áudio atrasado (Lookahead)
        int readPos = (writePos + 1) % (delaySamples + 1);
        for (int ch = 0; ch < numChannels; ++ch)
        {
            float inSample = buffer.getReadPointer(ch)[i];
            delayBuffer[ch][writePos] = inSample;
            float delayedSample = delayBuffer[ch][readPos];
            buffer.getWritePointer(ch)[i] = delayedSample * gainSmooth;
        }

        writePos = readPos;
    }
}

void AutoDeBreathProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();
    std::unique_ptr<juce::XmlElement> xml(state.createXml());
    copyXmlToBinary(*xml, destData);
}

void AutoDeBreathProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xmlState(getXmlFromBinary(data, sizeInBytes));
    if (xmlState != nullptr && xmlState->hasTagName(apvts.state.getType()))
        apvts.replaceState(juce::ValueTree::fromXml(*xmlState));
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new AutoDeBreathProcessor();
}
