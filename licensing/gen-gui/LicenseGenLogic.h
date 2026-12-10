#pragma once
// Logica compartida (sin GUI) del generador de licencias, para que el
// componente visual quede simple y para poder probarla por separado.
#include <juce_core/juce_core.h>
#include <juce_cryptography/juce_cryptography.h>
#include <juce_product_unlocking/juce_product_unlocking.h>

namespace nivelgen
{
    inline juce::File getExeDir()
    {
        return juce::File::getSpecialLocation (juce::File::currentExecutableFile).getParentDirectory();
    }

    inline juce::File getPrivateKeyFile() { return getExeDir().getChildFile ("privada_NO_COMPARTIR.txt"); }
    inline juce::File getLicensesDir()    { return getExeDir().getChildFile ("licencias_emitidas"); }

    inline bool hasKeys() { return getPrivateKeyFile().existsAsFile(); }

    struct KeyGenResult
    {
        bool ok = false;
        juce::String publicKey;
        juce::String errorMsg;
    };

    // Genera el par RSA y guarda la privada junto al ejecutable. No hace
    // nada si ya existe una (para no invalidar licencias ya emitidas).
    inline KeyGenResult generateKeys()
    {
        KeyGenResult r;
        auto privFile = getPrivateKeyFile();
        if (privFile.existsAsFile())
        {
            r.errorMsg = "Ya existe una clave privada en:\n" + privFile.getFullPathName()
                       + "\nNo se genera una nueva para no invalidar licencias ya emitidas.";
            return r;
        }
        juce::RSAKey pub, priv;
        juce::RSAKey::createKeyPair (pub, priv, 2048);
        if (! privFile.replaceWithText (priv.toString()))
        {
            r.errorMsg = "No se pudo escribir el archivo de la clave privada.";
            return r;
        }
        r.ok = true;
        r.publicKey = pub.toString();
        return r;
    }

    enum class LicenseKind { trial15, trial30, perpetual };

    struct LicenseResult
    {
        bool ok = false;
        juce::String keyfileText;
        juce::String label;
        juce::File   savedTo;
        juce::String errorMsg;
    };

    inline LicenseResult generateLicense (const juce::String& name, const juce::String& email,
                                          const juce::String& machine, LicenseKind kind)
    {
        LicenseResult r;
        auto privFile = getPrivateKeyFile();
        if (! privFile.existsAsFile())
        {
            r.errorMsg = "No se encontro la clave privada. Primero genera tu par de claves.";
            return r;
        }
        if (name.trim().isEmpty() || email.trim().isEmpty() || machine.trim().isEmpty())
        {
            r.errorMsg = "Completa nombre, correo e ID de maquina.";
            return r;
        }

        const juce::RSAKey priv (privFile.loadFileAsString().trim());

        if (kind == LicenseKind::perpetual)
        {
            r.keyfileText = juce::KeyGeneration::generateKeyFile ("NivelPlugin", email, name, machine, priv);
            r.label = "Perpetua";
        }
        else
        {
            const int days = (kind == LicenseKind::trial15 ? 15 : 30);
            const juce::Time expiry = juce::Time::getCurrentTime() + juce::RelativeTime::days ((double) days);
            r.keyfileText = juce::KeyGeneration::generateExpiringKeyFile ("NivelPlugin", email, name, machine, expiry, priv);
            r.label = juce::String (days) + " dias (vence " + expiry.toString (true, false) + ")";
        }

        auto outDir = getLicensesDir();
        outDir.createDirectory();
        const juce::String suffix = (kind == LicenseKind::trial15 ? "_15dias"
                                    : kind == LicenseKind::trial30 ? "_30dias" : "_perpetua");
        r.savedTo = outDir.getChildFile (name + suffix + "_"
                                        + juce::Time::getCurrentTime().formatted ("%Y%m%d_%H%M%S") + ".txt");
        r.savedTo.replaceWithText ("Cliente: " + name + "\nCorreo: " + email + "\nMaquina: " + machine
                                  + "\nTipo: " + r.label + "\n\n" + r.keyfileText);
        r.ok = true;
        return r;
    }
}
