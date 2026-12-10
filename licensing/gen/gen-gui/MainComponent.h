#pragma once
#include <juce_gui_extra/juce_gui_extra.h>
#include "LicenseGenLogic.h"

class MainComponent : public juce::Component
{
public:
    MainComponent()
    {
        setSize (560, 520);

        titleLbl.setText ("NivelLicenseGen", juce::dontSendNotification);
        titleLbl.setFont (juce::Font (juce::FontOptions (22.0f, juce::Font::bold)));
        addAndMakeVisible (titleLbl);

        // --- Seccion de claves (solo la primera vez) ---
        keysStatusLbl.setJustificationType (juce::Justification::centredLeft);
        addAndMakeVisible (keysStatusLbl);

        genKeysBtn.setButtonText ("Generar par de claves (solo la primera vez)");
        genKeysBtn.onClick = [this] { onGenerateKeys(); };
        addAndMakeVisible (genKeysBtn);

        // --- Seccion de emision de licencias ---
        nameCaption.setText ("Nombre del cliente:", juce::dontSendNotification);
        addAndMakeVisible (nameCaption);
        addAndMakeVisible (nameField);

        emailCaption.setText ("Correo (el registrado en tu pagina):", juce::dontSendNotification);
        addAndMakeVisible (emailCaption);
        addAndMakeVisible (emailField);

        machineCaption.setText ("ID de maquina (el que te paso el cliente):", juce::dontSendNotification);
        addAndMakeVisible (machineCaption);
        addAndMakeVisible (machineField);

        typeCaption.setText ("Tipo de licencia:", juce::dontSendNotification);
        addAndMakeVisible (typeCaption);
        typeBox.addItem ("Prueba de 15 dias", 1);
        typeBox.addItem ("Prueba de 30 dias", 2);
        typeBox.addItem ("Perpetua (sin vencimiento)", 3);
        typeBox.setSelectedId (3);
        addAndMakeVisible (typeBox);

        generateBtn.setButtonText ("Generar Licencia");
        generateBtn.onClick = [this] { onGenerateLicense(); };
        addAndMakeVisible (generateBtn);

        resultCaption.setText ("Clave generada (se copia sola al portapapeles):", juce::dontSendNotification);
        addAndMakeVisible (resultCaption);

        resultField.setMultiLine (true);
        resultField.setReadOnly (true);
        resultField.setScrollbarsShown (true);
        addAndMakeVisible (resultField);

        copyBtn.setButtonText ("Copiar de nuevo");
        copyBtn.onClick = [this] { juce::SystemClipboard::copyTextToClipboard (resultField.getText()); };
        addAndMakeVisible (copyBtn);

        statusLbl.setJustificationType (juce::Justification::centredLeft);
        addAndMakeVisible (statusLbl);

        refreshKeysStatus();
    }

    void resized() override
    {
        auto r = getLocalBounds().reduced (16);
        titleLbl.setBounds (r.removeFromTop (30));
        r.removeFromTop (8);

        keysStatusLbl.setBounds (r.removeFromTop (20));
        genKeysBtn.setBounds (r.removeFromTop (28));
        r.removeFromTop (14);

        auto row = [&] (juce::Label& cap, juce::Component& field, int fieldH = 24)
        {
            cap.setBounds (r.removeFromTop (18));
            field.setBounds (r.removeFromTop (fieldH));
            r.removeFromTop (8);
        };
        row (nameCaption, nameField);
        row (emailCaption, emailField);
        row (machineCaption, machineField);
        row (typeCaption, typeBox);

        generateBtn.setBounds (r.removeFromTop (30));
        r.removeFromTop (10);

        resultCaption.setBounds (r.removeFromTop (18));
        auto resultArea = r.removeFromTop (140);
        resultField.setBounds (resultArea);
        r.removeFromTop (6);
        copyBtn.setBounds (r.removeFromTop (26).removeFromLeft (160));
        r.removeFromTop (8);
        statusLbl.setBounds (r.removeFromTop (40));
    }

private:
    void refreshKeysStatus()
    {
        const bool has = nivelgen::hasKeys();
        keysStatusLbl.setText (has ? "Clave privada: ya existe (lista para emitir licencias)."
                                    : "Todavia no tienes tu par de claves.",
                               juce::dontSendNotification);
        keysStatusLbl.setColour (juce::Label::textColourId,
                                 has ? juce::Colour (0xff4caf50) : juce::Colour (0xffffa726));
        genKeysBtn.setEnabled (! has);
    }

    void onGenerateKeys()
    {
        const auto res = nivelgen::generateKeys();
        if (! res.ok)
        {
            juce::AlertWindow::showMessageBoxAsync (juce::AlertWindow::WarningIcon, "NivelLicenseGen", res.errorMsg);
            refreshKeysStatus();
            return;
        }
        juce::SystemClipboard::copyTextToClipboard (res.publicKey);
        resultField.setText (res.publicKey, juce::dontSendNotification);
        statusLbl.setText ("Clave publica copiada al portapapeles. Pegala en Source/License.h (kPublicKey).\n"
                            "La clave PRIVADA quedo en: " + nivelgen::getPrivateKeyFile().getFullPathName()
                          + "\nHaz una copia de respaldo y NUNCA la compartas.",
                           juce::dontSendNotification);
        refreshKeysStatus();
    }

    void onGenerateLicense()
    {
        nivelgen::LicenseKind kind = nivelgen::LicenseKind::perpetual;
        if (typeBox.getSelectedId() == 1) kind = nivelgen::LicenseKind::trial15;
        else if (typeBox.getSelectedId() == 2) kind = nivelgen::LicenseKind::trial30;

        const auto res = nivelgen::generateLicense (nameField.getText(), emailField.getText(),
                                                     machineField.getText(), kind);
        if (! res.ok)
        {
            juce::AlertWindow::showMessageBoxAsync (juce::AlertWindow::WarningIcon, "NivelLicenseGen", res.errorMsg);
            return;
        }
        resultField.setText (res.keyfileText, juce::dontSendNotification);
        juce::SystemClipboard::copyTextToClipboard (res.keyfileText);
        statusLbl.setText ("Licencia (" + res.label + ") copiada al portapapeles.\nGuardada en: "
                          + res.savedTo.getFullPathName(),
                           juce::dontSendNotification);
    }

    juce::Label titleLbl, keysStatusLbl;
    juce::TextButton genKeysBtn;

    juce::Label nameCaption, emailCaption, machineCaption, typeCaption, resultCaption, statusLbl;
    juce::TextEditor nameField, emailField, machineField;
    juce::ComboBox typeBox;
    juce::TextButton generateBtn, copyBtn;
    juce::TextEditor resultField;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainComponent)
};
