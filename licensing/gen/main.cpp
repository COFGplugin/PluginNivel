// NivelLicenseGen - herramienta de USO PERSONAL (solo para Carlos).
// NO se distribuye a los compradores. Genera las licencias que se le dan
// al cliente, y tambien el par de claves RSA la primera vez.
//
// Uso:
//   NivelLicenseGen --genkeys      -> genera el par de claves RSA una sola vez
//   NivelLicenseGen                -> pide nombre, correo, ID y tipo de licencia,
//                                      y genera el texto de la clave de activacion

#include <juce_core/juce_core.h>
#include <juce_cryptography/juce_cryptography.h>
#include <juce_product_unlocking/juce_product_unlocking.h>
#include <iostream>
#include <string>

using namespace juce;

static String ask (const String& prompt)
{
    std::cout << prompt;
    std::string line;
    std::getline (std::cin, line);
    return String (line).trim();
}

static void genKeys()
{
    const File exeDir = File::getSpecialLocation (File::currentExecutableFile).getParentDirectory();
    const File privFile = exeDir.getChildFile ("privada_NO_COMPARTIR.txt");

    if (privFile.existsAsFile())
    {
        std::cout << "Ya existe " << privFile.getFullPathName() << "\n";
        std::cout << "No se genera un par nuevo para no invalidar licencias ya emitidas.\n";
        return;
    }

    std::cout << "Generando par de claves RSA de 2048 bits...\n";
    RSAKey pub, priv;
    RSAKey::createKeyPair (pub, priv, 2048);

    privFile.replaceWithText (priv.toString());

    std::cout << "\n================= CLAVE PUBLICA =================\n";
    std::cout << pub.toString() << "\n";
    std::cout << "===================================================\n";
    std::cout << "\nPega ESA clave publica en Source/License.h (kPublicKey).\n";
    std::cout << "La clave PRIVADA se guardo en:\n  " << privFile.getFullPathName() << "\n";
    std::cout << "GUARDALA en un sitio seguro (backup) y NUNCA la compartas ni la subas a GitHub.\n";
}

static void generateLicense()
{
    const File exeDir = File::getSpecialLocation (File::currentExecutableFile).getParentDirectory();
    const File privFile = exeDir.getChildFile ("privada_NO_COMPARTIR.txt");

    if (! privFile.existsAsFile())
    {
        std::cout << "No encuentro " << privFile.getFullPathName() << "\n";
        std::cout << "Primero corre: NivelLicenseGen --genkeys\n";
        return;
    }

    const RSAKey priv (privFile.loadFileAsString().trim());

    const String name    = ask ("Nombre del cliente: ");
    const String email   = ask ("Correo (el que registro en la pagina): ");
    const String machine = ask ("ID de maquina (el que te paso el cliente): ");

    String choice;
    while (choice != "1" && choice != "2" && choice != "3")
    {
        std::cout << "\nTipo de licencia:\n";
        std::cout << "  1) Prueba de 15 dias\n";
        std::cout << "  2) Prueba de 30 dias\n";
        std::cout << "  3) Perpetua (sin vencimiento)\n";
        choice = ask ("Elige 1, 2 o 3: ");

        if (choice != "1" && choice != "2" && choice != "3")
            std::cout << "Opcion invalida, intenta de nuevo.\n";
    }

    String keyFileText;
    String label;

    if (choice == "1" || choice == "2")
    {
        const int days = (choice == "1" ? 15 : 30);
        const Time expiry = Time::getCurrentTime() + RelativeTime::days ((double) days);

        keyFileText = KeyGeneration::generateExpiringKeyFile ("NivelPlugin", email, name, machine, expiry, priv);
        label = String (days) + " dias (vence " + expiry.toString (true, false) + ")";
    }
    else
    {
        keyFileText = KeyGeneration::generateKeyFile ("NivelPlugin", email, name, machine, priv);
        label = "Perpetua";
    }

    std::cout << "\n================= LICENCIA (" << label << ") =================\n";
    std::cout << keyFileText << "\n";
    std::cout << "=================================================================\n";
    std::cout << "\nCopia ese texto completo (desde '=====' no, solo lo de adentro) y mandaselo al cliente\n";
    std::cout << "para que lo pegue en el campo de clave de activacion del plugin.\n";

    const File outDir = exeDir.getChildFile ("licencias_emitidas");
    outDir.createDirectory();
    const String safeName = name.isNotEmpty() ? name : "cliente";
    const String suffix = (choice == "1" ? "_15dias" : choice == "2" ? "_30dias" : "_perpetua");
    const File outFile = outDir.getChildFile (safeName + suffix + "_" + Time::getCurrentTime().formatted ("%Y%m%d_%H%M%S") + ".txt");
    outFile.replaceWithText ("Cliente: " + name + "\nCorreo: " + email + "\nMaquina: " + machine
                             + "\nTipo: " + label + "\n\n" + keyFileText);
    std::cout << "\n(Tambien se guardo una copia en " << outFile.getFullPathName() << ")\n";
}

int main (int argc, char* argv[])
{
    const bool wantsGenKeys = (argc > 1 && String (argv[1]) == "--genkeys");

    if (wantsGenKeys)
        genKeys();
    else
        generateLicense();

    return 0;
}
