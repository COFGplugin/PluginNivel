#pragma once
#include <juce_data_structures/juce_data_structures.h>
#include <juce_product_unlocking/juce_product_unlocking.h>

namespace nivel
{
    // Pega aqui la CLAVE PUBLICA que te imprime NivelLicenseGen --genkeys.
    // La clave PRIVADA nunca va aqui, ni se sube a GitHub.
    inline const char* kPublicKey = "5,c0e43b590cc5b6d5a465c809638809656d5f5e8e9a76122fa3914fb4a092b959d1170c039f22f21dddb27f88e6cabe63ec94b498f87b8795730e7799999d8b3a0f435672cf1c110325f7f266c7b8e5e3f009daee20e2fb316bf16455bfb373425468d9dcac560d71cd0ca9023200bdedca09ec33b4e1a475c32182cf0ca41dc9e06b737d2e8a37267bd3c2b9e3cb232f5d169720553ea09b2af1af017528f152d5253b32a9751df8ee8aaf426209626f36ed1f53a646ab21cb439522dbb711da0cd05d7b3a797a41960499c158f3b2cb9974a66622aa7ca7ce24a794b775ba3fd9714ca252c8089b626732dca4c80c22f29c11d5d3b114fabfc784afb9058395";
    inline const char* kProductID = "NivelPlugin";

    // Activacion local (sin servidor), usando el sistema de licencias de JUCE
    // (firma RSA). El plugin solo puede VERIFICAR con la clave publica, nunca
    // generar licencias el mismo.
    class License : public juce::OnlineUnlockStatus
    {
    public:
        License()
        {
            juce::PropertiesFile::Options opts;
            opts.applicationName   = "NivelPlugin";
            opts.filenameSuffix    = "settings";
            opts.folderName        = "NivelPlugin";
            opts.osxLibrarySubFolder = "Application Support";
            props = std::make_unique<juce::PropertiesFile> (opts);
            load();
        }

        juce::String getProductID() override { return kProductID; }
        bool doesProductIDMatch (const juce::String& returnedIDFromServer) override { return returnedIDFromServer == kProductID; }
        juce::RSAKey getPublicKey() override { return juce::RSAKey (kPublicKey); }
        void saveState (const juce::String& s) override { props->setValue ("license", s); props->saveIfNeeded(); }
        juce::String getState() override { return props->getValue ("license"); }
        juce::String getWebsiteName() override { return "NivelPlugin"; }
        juce::URL getServerAuthenticationURL() override { return {}; }
        juce::String readReplyFromWebserver (const juce::String&, const juce::String&) override { return {}; }

        // ID de esta maquina, para mostrarlo en la ventana de activacion.
        juce::String getMachineIdForDisplay()
        {
            return juce::OnlineUnlockStatus::MachineIDUtilities::getUniqueMachineID();
        }

        // Intenta activar con el texto de clave que el comprador pega en la
        // ventana (unico campo ademas del ID). No pide ni usa correo: el
        // correo ya quedo asociado a esa licencia desde el generador, pero
        // el plugin no lo vuelve a pedir ni a verificar.
        bool activateWithKeyFile (const juce::String& keyFileText, juce::String& msgOut)
        {
            const auto result = applyKeyFile (keyFileText.trim());
            if (result.failed())
            {
                msgOut = result.getErrorMessage();
                return false;
            }

            save();

            if (! isActivated())
            {
                // La firma era valida, pero no activo nada: puede ser que
                // no corresponda a este equipo, o que sea una prueba que ya
                // vencio.
                msgOut = "Esa clave no activo el plugin en este equipo.";
                return false;
            }

            msgOut = "Activado correctamente.";
            return true;
        }

        // true si hay activacion perpetua, o una licencia de prueba (15/30
        // dias) que todavia no ha vencido. OJO: para una licencia que
        // expira, isUnlocked() de JUCE se queda en false aunque este
        // correctamente activada -- por eso hay que revisar tambien
        // getExpiryTime() por separado.
        bool isActivated() const
        {
            if (isUnlocked())
                return true;

            const auto exp = getExpiryTime();
            return exp.toMilliseconds() > 0 && juce::Time::getCurrentTime() < exp;
        }

        // Para mostrarle al usuario "vence el ...". Vacio si es perpetua o
        // si no hay nada activado.
        juce::String getExpiryForDisplay() const
        {
            if (isUnlocked())
                return {};

            const auto exp = getExpiryTime();
            return exp.toMilliseconds() > 0 ? exp.toString (true, false) : juce::String();
        }

    private:
        std::unique_ptr<juce::PropertiesFile> props;
    };
}
