export interface ServedPrintFile {
    /** Address to put in the project_file command's url field. */
    url: string;
    /** Resolves true once the printer has downloaded the whole file, false on timeout. */
    fetched(timeoutMs: number): Promise<boolean>;
    close(): Promise<void>;
}
/** The address of this computer on the network that reaches the printer. */
export declare function localAddressFacing(printerHost: string): Promise<string>;
export declare function servePrintFile(filePath: string, printerHost: string, fileName: string): Promise<ServedPrintFile>;
