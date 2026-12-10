#pragma once
#include <juce_gui_basics/juce_gui_basics.h>
#include "License.h"

namespace nivel
{
    // Ventana de activacion. Contenido EXACTO pedido:
    //   - ID de esta maquina (solo lectura) + boton "Copiar ID"
    //   - campo de clave de activacion
    //   - boton "Activar"
    // Nada mas (sin campo de correo). Si la clave es invalida, se muestra
    // una ventana emergente de error y punto (no hay pista adicional).
    class LicenseDialogComponent : public juce::Component
    {
    public:
        explicit LicenseDialogComponent (License& lic) : license (lic)
        {
            setOpaque (true);

            titleLbl.setJustificationType (juce::Justification::centred);
            titleLbl.setFont (juce::Font (juce::FontOptions (20.0f, juce::Font::bold)));
            addAndMakeVisible (titleLbl);

            idCaption.setText ("ID de esta maquina:", juce::dontSendNotification);
            addAndMakeVisible (idCaption);

            idField.setReadOnly (true);
            idField.setMultiLine (false);
            addAndMakeVisible (idField);

            copyBtn.setButtonText ("Copiar ID");
            copyBtn.onClick = [this]
            {
                juce::SystemClipboard::copyTextToClipboard (idField.getText());
            };
            addAndMakeVisible (copyBtn);

            keyCaption.setText ("Clave de activacion:", juce::dontSendNotification);
            addAndMakeVisible (keyCaption);

            keyField.setMultiLine (true);
            keyField.setReturnKeyStartsNewLine (true);
            addAndMakeVisible (keyField);

            activateBtn.setButtonText ("Activar");
            activateBtn.onClick = [this] { tryActivate(); };
            addAndMakeVisible (activateBtn);

            closeBtn.setButtonText ("Cerrar");
            closeBtn.onClick = [this] { setVisible (false); };
            addAndMakeVisible (closeBtn);

            statusLbl.setJustificationType (juce::Justification::centred);
            addAndMakeVisible (statusLbl);

            refresh();
        }

        // Actualiza el ID mostrado y el estado (muestra/oculta "Cerrar").
        void refresh()
        {
            idField.setText (license.getMachineIdForDisplay(), juce::dontSendNotification);

            const bool activated = license.isActivated();
            closeBtn.setVisible (activated);

            if (activated)
            {
                juce::String msg = "Activado.";
                const auto exp = license.getExpiryForDisplay();
                if (exp.isNotEmpty())
                    msg += "  Vence: " + exp;

                statusLbl.setText (msg, juce::dontSendNotification);
                statusLbl.setColour (juce::Label::textColourId, juce::Colour (0xff4caf50));
            }
            else
            {
                statusLbl.setText ({}, juce::dontSendNotification);
            }
        }

        void setTexts (const juce::String& title, const juce::String& idCap, const juce::String& copyTxt,
                       const juce::String& keyCap, const juce::String& activateTxt, const juce::String& closeTxt)
        {
            titleLbl.setText (title, juce::dontSendNotification);
            idCaption.setText (idCap, juce::dontSendNotification);
            copyBtn.setButtonText (copyTxt);
            keyCaption.setText (keyCap, juce::dontSendNotification);
            activateBtn.setButtonText (activateTxt);
            closeBtn.setButtonText (closeTxt);
        }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xee202020));
            g.setColour (juce::Colour (0xff2d2d2d));
            g.fillRoundedRectangle (box.toFloat(), 10.0f);
            g.setColour (juce::Colours::grey);
            g.drawRoundedRectangle (box.toFloat(), 10.0f, 1.0f);
        }

        void resized() override
        {
            auto area = getLocalBounds();
            const int boxW = juce::jmin (420, area.getWidth() - 40);
            const int boxH = juce::jmin (330, area.getHeight() - 40);
            box = area.withSizeKeepingCentre (boxW, boxH);

            auto r = box.reduced (18);
            titleLbl.setBounds (r.removeFromTop (28));
            r.removeFromTop (12);

            idCaption.setBounds (r.removeFromTop (18));
            auto idRow = r.removeFromTop (28);
            copyBtn.setBounds (idRow.removeFromRight (90));
            idRow.removeFromRight (6);
            idField.setBounds (idRow);
            r.removeFromTop (14);

            keyCaption.setBounds (r.removeFromTop (18));
            keyField.setBounds (r.removeFromTop (90));
            r.removeFromTop (12);

            statusLbl.setBounds (r.removeFromTop (20));
            r.removeFromTop (8);

            auto btnRow = r.removeFromTop (32);
            if (closeBtn.isVisible())
            {
                closeBtn.setBounds (btnRow.removeFromRight (100));
                btnRow.removeFromRight (8);
            }
            activateBtn.setBounds (btnRow.removeFromRight (120));
        }

        // Bloquea clics hacia lo que esta debajo mientras esta visible.
        void mouseDown (const juce::MouseEvent&) override {}

    private:
        void tryActivate()
        {
            juce::String msg;
            const bool ok = license.activateWithKeyFile (keyField.getText(), msg);
            refresh();

            if (ok)
            {
                juce::AlertWindow::showMessageBoxAsync (juce::AlertWindow::InfoIcon,
                                                         "NivelPlugin", "Activado correctamente.");
            }
            else
            {
                juce::ignoreUnused (msg);
                juce::AlertWindow::showMessageBoxAsync (juce::AlertWindow::WarningIcon,
                                                         "Error de activacion",
                                                         "La clave ingresada no es valida.");
            }
        }

        License& license;
        juce::Rectangle<int> box;

        juce::Label titleLbl { "title", "Activar NivelPlugin" };
        juce::Label idCaption { "idCap", "ID de esta maquina:" };
        juce::TextEditor idField;
        juce::TextButton copyBtn;
        juce::Label keyCaption { "keyCap", "Clave de activacion:" };
        juce::TextEditor keyField;
        juce::TextButton activateBtn;
        juce::TextButton closeBtn;
        juce::Label statusLbl;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LicenseDialogComponent)
    };
}
