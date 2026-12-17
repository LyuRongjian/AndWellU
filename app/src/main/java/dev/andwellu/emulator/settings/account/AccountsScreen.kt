@file:OptIn(ExperimentalMaterial3Api::class)

package dev.andwellu.emulator.settings.account

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TextField
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.LinkAnnotation
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.TextLinkStyles
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextDecoration
import androidx.compose.ui.text.withLink
import androidx.compose.ui.unit.dp
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.string.parseHexOrNull
import dev.andwellu.emulator.common.ui.components.DateField
import dev.andwellu.emulator.common.ui.components.Header
import dev.andwellu.emulator.common.ui.components.ScreenContent
import dev.andwellu.emulator.common.ui.components.SelectField
import dev.andwellu.emulator.common.ui.components.SingleSelection
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeAccount
import dev.andwellu.emulator.nativeinterface.NativeAccount.AccountGender
import dev.andwellu.emulator.nativeinterface.NativeAccount.MAX_ACCOUNT_COUNT
import dev.andwellu.emulator.nativeinterface.NativeAccount.MIN_ACCOUNT_COUNT
import dev.andwellu.emulator.nativeinterface.NativeSettings
import dev.andwellu.emulator.nativeinterface.NativeSettings.NetworkService

private val Countries = NativeAccount.getAccountCountries().toList()
private val CountriesIndices = Countries.map { it.index }
private val CountriesMap = Countries.associate { it.index to it.name }

@Composable
fun AccountSettingsScreen(
    navigateBack: () -> Unit,
    accountsViewModel: AccountsViewModel = viewModel(),
) {
    val accounts by accountsViewModel.accounts.collectAsState()
    val activeAccountData by accountsViewModel.activeAccountData.collectAsState()
    val activeAccount = activeAccountData.account
    val onlineFullyValid =
        activeAccount.isValid && accountsViewModel.onlineFilesStatus.hasRequiredOnlineFiles
    val hasCustomNetworkConfiguration = remember { NativeSettings.hasCustomNetworkConfiguration() }
    var showCreateAccountDialog by remember { mutableStateOf(false) }
    var showDeleteAccountDialog by remember { mutableStateOf(false) }

    DisposableEffect(Unit) {
        onDispose {
            accountsViewModel.saveActiveAccount()
        }
    }

    ScreenContent(
        appBarText = tr("Account settings"),
        navigateBack = navigateBack,
    ) {
        SingleSelection(
            label = tr("Active account"),
            iconRes = R.drawable.ic_account_circle,
            choice = activeAccount,
            choices = accounts,
            choiceToString = { String.format("%s (%x)", it.miiName, it.persistentId) },
            onChoiceChanged = { accountsViewModel.setActiveAccount(it.persistentId) })

        Spacer(modifier = Modifier.height(16.dp))

        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Button(
                enabled = accounts.size < MAX_ACCOUNT_COUNT,
                onClick = { showCreateAccountDialog = true }) {
                ButtonIconText(R.drawable.ic_person_add, tr("Create"))
            }

            OutlinedButton(
                enabled = accounts.size > MIN_ACCOUNT_COUNT,
                onClick = { showDeleteAccountDialog = true }) {
                ButtonIconText(R.drawable.ic_person_remove, tr("Delete"))
            }
        }

        Spacer(modifier = Modifier.height(16.dp))

        SingleSelection(
            label = tr("Network service") + " (${activeAccount.miiName})",
            iconRes = R.drawable.ic_public,
            enabled = onlineFullyValid,
            choice = if (onlineFullyValid) activeAccountData.networkService else NetworkService.OFFLINE,
            choiceToString = { networkServiceToString(it) },
            choices = listOf(
                NetworkService.OFFLINE,
                NetworkService.NINTENDO,
                NetworkService.PRETENDO,
                NetworkService.CUSTOM,
            ),
            isChoiceEnabled = { it != NetworkService.CUSTOM || hasCustomNetworkConfiguration },
            onChoiceChanged = accountsViewModel::setNetworkServiceForActiveAccount
        )

        OnlinePlayRequirements(
            account = activeAccount,
            onlineFilesStatus = accountsViewModel.onlineFilesStatus,
            onlineFullyValid = onlineFullyValid,
            onGetOnlineValidationErrors = accountsViewModel::getActiveAccountValidationErrors
        )

        AccountInformation(
            account = activeAccount,
            onDataChange = accountsViewModel::updateActiveAccount,
        )
    }

    if (showCreateAccountDialog) {
        CreateAccountDialog(
            onDismissRequest = { showCreateAccountDialog = false },
            onCreateAccount = {
                accountsViewModel.createAccount(it)
                showCreateAccountDialog = false
            },
            onValidateCreateAccount = accountsViewModel::validateCreateAccount
        )
    }

    if (showDeleteAccountDialog) {
        DeleteActiveAccountConfirmationDialog(
            onDismissRequest = { showDeleteAccountDialog = false },
            onConfirmation = {
                accountsViewModel.deleteActiveAccount()
                showDeleteAccountDialog = false
            },
            account = activeAccount,
        )
    }
}

@Composable
private fun ButtonIconText(iconRes: Int, text: String) {
    Icon(
        painter = painterResource(iconRes),
        contentDescription = null,
        modifier = Modifier.size(18.dp),
    )
    Spacer(modifier = Modifier.width(6.dp))
    Text(text)
}

@Composable
private fun AccountStatusIcon(isValid: Boolean) {
    val resId: Int
    val tint: Color

    if (isValid) {
        resId = R.drawable.ic_check_circle
        tint = MaterialTheme.colorScheme.primary
    } else {
        resId = R.drawable.ic_warning
        tint = MaterialTheme.colorScheme.error
    }

    Icon(
        painter = painterResource(resId),
        modifier = Modifier.padding(end = 8.dp),
        tint = tint,
        contentDescription = null
    )
}

@Composable
private fun OnlinePlayRequirements(
    account: NativeAccount.Account,
    onlineFilesStatus: OnlineFilesStatus,
    onlineFullyValid: Boolean,
    onGetOnlineValidationErrors: () -> Array<NativeAccount.OnlineValidationError>,
) {
    var onlineValidationErrors by remember {
        mutableStateOf<Array<NativeAccount.OnlineValidationError>?>(
            null
        )
    }

    Header(tr("Online play requirements"))

    Row(
        modifier = Modifier.padding(8.dp), verticalAlignment = Alignment.CenterVertically
    ) {
        AccountStatusIcon(onlineFullyValid)
        Text(getAccountStatus(account, onlineFilesStatus))
    }

    if (!onlineFullyValid) {
        Button(
            onClick = {
                onlineValidationErrors = onGetOnlineValidationErrors()
            }, modifier = Modifier.padding(top = 2.dp, bottom = 8.dp, start = 8.dp, end = 8.dp)
        ) {
            ButtonIconText(R.drawable.ic_fact_check, tr("Show online status"))
        }
    }

    OnlineTutorial()

    onlineValidationErrors?.let {
        OnlineErrorsDialog(
            validationErrors = it, onDismissRequest = { onlineValidationErrors = null })
    }
}

@Composable
private fun OnlineErrorsDialog(
    validationErrors: Array<NativeAccount.OnlineValidationError>,
    onDismissRequest: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismissRequest,
        title = { Text(tr("Online status")) },
        text = {
            Column(modifier = Modifier.verticalScroll(rememberScrollState())) {
                validationErrors.forEachIndexed { index, error ->
                    Text(
                        modifier = Modifier.padding(horizontal = 2.dp, vertical = 4.dp),
                        text = getErrorMessage(error)
                    )

                    if (index < validationErrors.lastIndex) {
                        HorizontalDivider()
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = onDismissRequest) { ButtonIconText(R.drawable.ic_check, tr("OK")) }
        },
    )
}

private fun getErrorMessage(error: NativeAccount.OnlineValidationError): String {
    return when (error) {
        is NativeAccount.AccountError -> getAccountErrorMessage(error.accountError)
        is NativeAccount.CorruptedOTP -> tr("otp.bin is invalid")
        is NativeAccount.CorruptedSEEPROM -> tr("seeprom.bin is invalid")
        is NativeAccount.MissingFile -> tr("Missing certificate and key files:") + "\n${error.file}"
        is NativeAccount.MissingOTP -> tr("otp.bin missing in AndWellU directory")
        is NativeAccount.MissingSEEPROM -> tr("seeprom.bin missing in AndWellU directory")
    }
}

private fun getAccountErrorMessage(error: Int): String = when (error) {
    NativeAccount.OnlineAccountError.NO_ACCOUNT_ID -> tr("AccountId missing (The account is not connected to a NNID/PNID)")
    NativeAccount.OnlineAccountError.NO_PASSWORD_CACHED -> tr("IsPasswordCacheEnabled is set to false (The remember password option on your Wii U must be enabled for this account before dumping it)")
    NativeAccount.OnlineAccountError.PASSWORD_CACHE_EMPTY -> tr("AccountPasswordCache is empty (The remember password option on your Wii U must be enabled for this account before dumping it)")
    NativeAccount.OnlineAccountError.NO_PRINCIPAL_ID -> tr("PrincipalId missing")
    else -> throw IllegalArgumentException("Unexpected account error $error")
}

private fun getAccountStatus(
    account: NativeAccount.Account,
    onlineFilesStatus: OnlineFilesStatus,
): String {
    if (onlineFilesStatus.hasRequiredOnlineFiles) {
        return if (account.isValid) tr("Selected account is a valid online account")
        else tr("Selected account is not linked to a NNID or PNID")
    }

    return when {
        onlineFilesStatus.isOTPPresent && onlineFilesStatus.isSEEPREOMPresent -> tr("OTP and SEEPROM present but no certificate files were found")
        onlineFilesStatus.isOTPPresent != onlineFilesStatus.isSEEPREOMPresent -> tr("OTP.bin or SEEPROM.bin is missing")
        else -> tr("Online play is not set up. Follow the guide below to get started")
    }
}

@Composable
private fun OnlineTutorial() {
    Row(modifier = Modifier.padding(8.dp), verticalAlignment = Alignment.CenterVertically) {
        Icon(
            painter = painterResource(R.drawable.ic_help),
            contentDescription = null,
            modifier = Modifier.size(18.dp),
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Spacer(Modifier.width(6.dp))
        Text(
            text = buildAnnotatedString {
                withLink(
                    LinkAnnotation.Url(
                        stringResource(R.string.cemu_online_guide), TextLinkStyles(
                            style = SpanStyle(
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                textDecoration = TextDecoration.Underline,
                            ),
                        )
                    )
                ) {
                    append(tr("Online play tutorial"))
                }
            })
    }
}

@Composable
private fun AccountInformation(
    account: NativeAccount.Account,
    onDataChange: (NativeAccount.Account) -> Unit,
) {
    Header(tr("Account information"))

    TextField(
        value = account.persistentId.toUInt().toString(16),
        modifier = Modifier
            .fillMaxWidth()
            .padding(8.dp),
        singleLine = true,
        onValueChange = {},
        readOnly = true,
        label = { Text(tr("PersistentId")) },
        leadingIcon = { Icon(painterResource(R.drawable.ic_tag), contentDescription = null) },
    )

    TextField(
        value = account.miiName,
        modifier = Modifier
            .fillMaxWidth()
            .padding(8.dp),
        singleLine = true,
        onValueChange = { onDataChange(account.copy(miiName = it)) },
        label = { Text(tr("Mii name")) },
        leadingIcon = { Icon(painterResource(R.drawable.ic_account_circle), contentDescription = null) },
    )

    DateField(
        label = tr("Birthday"),
        iconRes = R.drawable.ic_cake,
        dateMillis = account.birthday,
        onDateChange = { onDataChange(account.copy(birthday = it)) },
    )

    SelectField(
        choice = account.gender,
        choiceToString = { accountGenderToString(it) },
        choices = listOf(
            AccountGender.FEMALE,
            AccountGender.MALE,
        ),
        onChoiceChanged = { onDataChange(account.copy(gender = it)) },
        label = tr("Gender"),
        iconRes = R.drawable.ic_wc,
    )

    TextField(
        value = account.email,
        modifier = Modifier
            .fillMaxWidth()
            .padding(8.dp),
        singleLine = true,
        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Email),
        onValueChange = { onDataChange(account.copy(email = it)) },
        label = { Text(tr("Email")) },
        leadingIcon = { Icon(painterResource(R.drawable.ic_mail), contentDescription = null) },
    )

    SelectField(
        label = tr("Country"),
        iconRes = R.drawable.ic_public,
        choice = account.country,
        choiceToString = { CountriesMap[it] ?: it.toString() },
        choices = CountriesIndices,
        onChoiceChanged = { onDataChange(account.copy(country = it)) },
    )
}

@Composable
private fun DeleteActiveAccountConfirmationDialog(
    account: NativeAccount.Account,
    onDismissRequest: () -> Unit,
    onConfirmation: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismissRequest,
        title = { Text(tr("Confirmation")) },
        text = {
            Text(
                tr(
                    "Are you sure you want to delete the account {0} with id {1}?",
                    account.miiName,
                    account.persistentId.toUInt().toString(16)
                )
            )
        },
        confirmButton = {
            TextButton(onClick = onConfirmation) { ButtonIconText(R.drawable.ic_check, tr("Yes")) }
        },
        dismissButton = {
            TextButton(onClick = onDismissRequest) { ButtonIconText(R.drawable.ic_close, tr("No")) }
        },
    )
}

@Composable
private fun CreateAccountDialog(
    onDismissRequest: () -> Unit,
    onValidateCreateAccount: (CreateAccount) -> CreateAccountError?,
    onCreateAccount: (CreateAccount) -> Unit,
) {
    var createAccount by remember {
        mutableStateOf(
            CreateAccount(
                persistentId = NativeAccount.MIN_PERSISTENT_ID.toInt(),
                miiName = "",
            )
        )
    }

    val createError by remember { derivedStateOf { onValidateCreateAccount(createAccount) } }

    AlertDialog(
        onDismissRequest = onDismissRequest,
        title = { Text(tr("Create new account")) },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                TextField(
                    value = createAccount.miiName,
                    singleLine = true,
                    isError = createError != null,
                    supportingText = {
                        if (createError is CreateAccountError.EmptyMiiName) {
                            Text(tr("Account name may not be empty!"))
                        }
                    },
                    onValueChange = { createAccount = createAccount.copy(miiName = it) },
                    label = { Text(tr("Mii name")) },
                    leadingIcon = { Icon(painterResource(R.drawable.ic_account_circle), contentDescription = null) },
                )
                TextField(
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Ascii),
                    value = createAccount.persistentId?.toUInt()?.toString(16) ?: "",
                    singleLine = true,
                    isError = createError != null,
                    supportingText = {
                        val errorMessage = when (val currentError = createError) {
                            is CreateAccountError.ConflictingPersistentId -> tr(
                                "The persistent id {0} is already in use by account {1}!",
                                currentError.existingPersistentId.toUInt().toString(16),
                                currentError.existingMiiName,
                            )

                            CreateAccountError.EmptyPersistentId -> tr("No persistent id entered!")
                            CreateAccountError.InvalidPersistentId -> tr(
                                "The persistent id must be greater than {0}!",
                                NativeAccount.MIN_PERSISTENT_ID.toString(16)
                            )

                            else -> return@TextField
                        }

                        Text(errorMessage)
                    },
                    onValueChange = {
                        if (it.isEmpty()) {
                            createAccount = createAccount.copy(persistentId = null)
                            return@TextField
                        }
                        val hexValue = it.parseHexOrNull() ?: return@TextField
                        createAccount = createAccount.copy(persistentId = hexValue.toInt())
                    },
                    label = { Text(tr("PersistentId")) },
                    leadingIcon = { Icon(painterResource(R.drawable.ic_tag), contentDescription = null) },
                )
            }
        },
        confirmButton = {
            TextButton(
                enabled = createError == null,
                onClick = { onCreateAccount(createAccount) },
            ) {
                ButtonIconText(R.drawable.ic_check, tr("OK"))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismissRequest) { ButtonIconText(R.drawable.ic_close, tr("Cancel")) }
        })
}

private fun accountGenderToString(gender: Byte) = when (gender) {
    AccountGender.FEMALE -> tr("Female")
    AccountGender.MALE -> tr("Male")
    else -> throw IllegalArgumentException("Invalid account gender: $gender")
}

private fun networkServiceToString(networkService: Int) = when (networkService) {
    NetworkService.OFFLINE -> tr("Offline")
    NetworkService.NINTENDO -> tr("Nintendo")
    NetworkService.PRETENDO -> tr("Pretendo")
    NetworkService.CUSTOM -> tr("Custom")
    else -> throw IllegalArgumentException("Invalid network service: $networkService")
}

