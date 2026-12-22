var warnedAboutMarchUnrecognized = false;

Array.prototype.flat1 = function() {
    return this.reduce((acc, val) => acc.concat(val), []);
};

function replaceMarch(compilationDb, argument) {
    if (argument === "-march=armv7-a")
        return ["--target=armv7hl-linux-gnu", argument];
    else if (argument === "-march=armv8-a")
        return ["--target=aarch64-linux-gnu", argument];
    else if (argument === "-march=i686")
        return argument;

    if (!warnedAboutMarchUnrecognized) {
        console.warn(qsTr("%1: Unrecognized -march code: %2")
                     .arg(compilationDb)
                     .arg(argument.replace("-march=", "")));
        warnedAboutMarchUnrecognized = true;
    }

    return argument;
}

export function mapCompilationDatabasePaths() {
    // Projects may use a subdirectory to store sources
    var maxDepth = 1;
    // Do a wide search as multiple compile DBs may appear deeper in the tree
    // depending on the way a particular package is built.
    var compilationDb = utils.findFile_wide(".", maxDepth, "compile_commands.json");
    if (!compilationDb)
        return [true, ""];

    utils.updateFile(compilationDb, function (data) {
        var target = configuration.effectiveTarget();
        var sysroot = buildEngine.sharedTargetsPath + '/' + target;
        var toolsPath = buildEngine.buildTargetToolsPath(target);

        var objects = JSON.parse(data);

        var warnedAboutCommandField = false;
        var badCommands = new Set;
        objects = objects.reduce((acc, object) => {
            if (object.command) {
                if (!warnedAboutCommandField) {
                    console.warn(qsTr("%1: The \"command\" field is not supported - unit(s) excluded")
                            .arg(compilationDb));
                    warnedAboutCommandField = true;
                }
                return acc;
            }

            var command = object.arguments[0];
            var commandBaseName = command.substring(command.lastIndexOf('/') + 1);
            if (/^(.*-)?(gcc|g\+\+|c\+\+|cc|c89|c99)$/.test(commandBaseName)) {
                command = toolsPath + "/gcc";
            } else {
                if (!badCommands.has(command)) {
                    console.warn(qsTr("%1: Unrecognized compiler executable \"%2\" - unit(s) excluded")
                            .arg(compilationDb).arg(command));
                    badCommands.add(command);
                }
                return acc;
            }
            object.arguments[0] = command;

            object.arguments.forEach((arg, index) => {
                if (arg.startsWith("-march="))
                    object.arguments[index] = replaceMarch(compilationDb, arg);
            });
            object.arguments = object.arguments.flat1();

            acc.push(object);
            return acc;
        }, []);

        data = JSON.stringify(objects, null, 1);

        var sharedHomeMountPointRx =
            new RegExp(utils.regExpEscape(buildEngine.sharedHomeMountPoint), "g");
        data = data.replace(sharedHomeMountPointRx, buildEngine.sharedHomePath);
        var sharedSrcMountPointRx =
            new RegExp(utils.regExpEscape(buildEngine.sharedSrcMountPoint), "g");
        data = data.replace(sharedSrcMountPointRx, buildEngine.sharedSrcPath);

        data = data.replace(/("([^/]*[^/.])?)\/+(usr|lib(64)?|opt)\b/g, "$1" + sysroot + "/$3");

        return data;
    });

    return [true, ""];
}
