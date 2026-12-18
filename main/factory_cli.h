/**
 * @file factory_cli.h
 * @brief UART0 (115200 8N1) factory line provisioning task.
 */
#ifndef FACTORY_CLI_H_
#define FACTORY_CLI_H_

#ifdef __cplusplus
extern "C" {
#endif

/** Start the UART0 factory serial command listener (call once from app_main). */
void factory_cli_start(void);

#ifdef __cplusplus
}
#endif

#endif /* FACTORY_CLI_H_ */
