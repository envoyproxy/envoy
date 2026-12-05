// Copyright Envoy Project Authors
// SPDX-License-Identifier: Apache-2.0

#include "source/common/jwt/verify.h"

#include "test/common/jwt/test_common.h"

#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace JwtVerify {
namespace {

// ML-DSA ("AKP" keys and the "ML-DSA-44", "ML-DSA-65" and "ML-DSA-87" algorithms) is defined for
// JOSE by RFC 9964: pure ML-DSA (FIPS 204) with an empty context string.
//
// The keys and tokens below were generated with Python's ``cryptography`` package, which uses
// OpenSSL, so these tests also check interoperability with an independent implementation:
//
//   from cryptography.hazmat.primitives.asymmetric import mldsa
//   key = mldsa.MLDSA65PrivateKey.from_seed_bytes(hashlib.sha256(label).digest())
//   pub = base64url(key.public_key().public_bytes_raw())
//   jwt = header + "." + payload + "." + base64url(key.sign((header + "." + payload).encode()))
//
// where ``label`` is given above each public key, and header and payload are base64url encoded
// without padding.

// SPELLCHECKER(off)
// ML-DSA-44 seed: SHA-256 of "envoy jwt ML-DSA-44 test key"
const std::string MlDsa44PublicKey =
    "-WI2z6xZJyl6ZSD76Bj2arygyU8_zPJ615cAKXYt2k_eprSXIPNfi8CoF--5zwulbROo6g13zq1D"
    "ErD-Qyb6_fhX11kNnCzhazp-9J0sBH1-3bgVuyff75NPVxR8Ezwi8zFyzpUTjoMw3A54UqL1A_c_"
    "PwRBvCnsGeZ0B-KeU2GgcFd7A0y249bdXv22bzJHM4Br2tlpYh4PS47hAku-tFNJIlKirsssUlNG"
    "pi9sOiSLPYV0QLm-jhHT6XmZrFoT3WicTxVbq8us8Yicp7rWVotvF-DKopYzg4vlMSwrnAQHmWPF"
    "yC_JK4M5_JQtigb0c0TGxboxWXBpO3em8XDlvv1TUbo6VcEM_3rkE8W4ru-bWQB1iZyYXTRSIO7p"
    "KUEw6TLLWFUdUnFczIOshmDqADnV9Z66i7CZxWHZ1xMJO0lgEjHiyClSvmB_Enjrs4-8LMm7pG8c"
    "cOPBcHjnQorXIk76Pjc6GNcsL-McHgGIZy8_axZYraOkksO6gKJrzi91mdkEXw6SW-Nnsd7plnMb"
    "NdJGmBevvsgELxUMVOlxEljVglCaImfzjGpmVa8CGj_4kyPYWtP6fcE3qO4GBE90QrH9xPVggIS5"
    "-Kz-ZmDwuNwUas5CGVVv4p1Q_pXTYH17h7jycfuc9ro3WX_qB_nHalBtRTX0prXvY54syJToIkxb"
    "2zRELJqyzAnHt1xsO1aXnh4Jwr38YZ1JxNmfEhjtKU2SlxnBZcMWRr9UzpeEV5mK0VAObs0wc57z"
    "P28ZvgFPvCdX8ng61rahz4nmED5ppjDkEpItRrGo3N26HSkKqk7OReGqUVd7rJ9vxHmJHGgYCOuR"
    "pAyoiJO7BeWafnX5StdLc4SFchQ3V2SW3zwCYYLKuKXNTT-2amF8VXuI1gm1lrW4BezBaStBULqo"
    "1mbWUqauHE7qm6KGClfU-VApeJk1MsWJwEL-jVev6H7pYCxWJITkkCfOH_JP0fyjY6hGhVpq2jeJ"
    "oBmfiujk4COTV1VeND7s6tNUsbt_wCL_uJw2DJWtv6n8sOU3BWQ9SIxBnowu8i5-EwzXV2e2r5Uu"
    "KbMNPUS56zzmEgQzJgPmbrgrvdtIP3qZ_XmSmHpCFPklh-lA7I9FsLvvuMRs9vOUTH8Hfl4Do7nK"
    "gRAxmgsa1zlU-QEgRvOhktd79FT_2zQ_buni1UGzjRj87dnj5F5OhIrxdPMNjgZ9U6JU_nFrFmvH"
    "bMSAjNROWKFtPQ2ucs6Eh5XtfEqde0wImDUJG5fwMkmRU0jAGuaGsc-Hju5i_zg-cgb6O0Kj-Zew"
    "oX3cpZW87o9-39sXe26_tVI6L-huovDiZ_asNmVDkH5nCFMzkRWAip32PKQ5yzmtePWWVu0eMegB"
    "xqebj8ARHoBXhHXM9AbTA-GOjC96DTYR10w6SaWjf5IDuc9ac6EFcCu4kwj19dpjBCl4yxwmuQca"
    "B-ywsuJoXTmIVaPNyBTInXhPdMo_liWjNTofNexh4eWSxiXTwbDe_21z2EvnQNW7NueASaQ-mGGO"
    "2r0fWKA2fRRIkasJyhyOkFn75zweD0KJqjlnY7lO845drs2sdSZVipNxaD2329gBk6sOHsg73pDX"
    "x7LpBdpfqFk3qMKoVTuFCz_xCPvTzXn92pK45voaEa9OcJ4_qgYy0vn19bEq2R6dvLmhnEvyH5TP"
    "p4z_CrHWxYWm9g8ZtQHTgEARTxivMTd08b__tklbp6OLSgRrA98-CGFnHhaGnaUxVqVNsYllAR1A"
    "BQ";

// ML-DSA-65 seed: SHA-256 of "envoy jwt ML-DSA-65 test key"
const std::string MlDsa65PublicKey =
    "8QH6B16HubjVOF5KkhI1BiPvxWN88dZswJsmrIEWvUzsMdxex_NAsHexqLHDYQAodvx1Tt0-toJc"
    "XQVjxTEiNUsF7VjBcHtOicoBGi6aWptPq8fpjiS3ojdD6F4ZNFzpIbxIu7psCsxIQb954UBkw18j"
    "_0Rmx2bval4R5tcmGdZKEkMSbBlGxBboYYj3A8OCyvyQ2TMITfBHzpN9T-hUjlwn3K_1FcwPqRee"
    "pvfrDh8ax1x2Zpt5qF_vOEPslnsC1YhsEjd1X4g7DpGDqOivPMxyNzmpnHWya7nkvihSVKrYykQ7"
    "mNFUHp_4-s8pLehY5IRRi932Jc3YvvozrCYGcWI6lvzsAryeiQqCKcYd42ZxVQmZdKh5T70dL_CF"
    "Ms8rHuW0rx_VHDW7sQep9aQkdEL6zrmpTguhppczHnbOROlfkdXV6HY9YMcUlyUfb6KlOx4ic-dI"
    "jP3oNMRzXbJE6s3U_ELLsrrYU-a1JzuT6xiLBtJEUZ9npIPRC3xNGuG9srUmurcnOa6GseDCZCvf"
    "_v4MtJ21-BqOyH-7akjjcZJwtcakPVcWK8a3zNC6tuBdVy0lDVqsVtRIlZnaWD6MldT4zALuPUn2"
    "tJr5YNCrjhAjsoFUjhntKYk4ffjDT36IIGlZ8AZdT2FgQmehu5kdh_u9U6sdvJkkGcYnRzHPcfir"
    "IEH3DvnZAudmCPUWc-2XaZG7nQPNYQL-kcHued1C6YEzeH8f8OLzNeJ2ihvKqTaJElJcDkRI6x5m"
    "VsnCg-WjhI-Zm3U7YsURcuem_5Rz285QV8JPhDYjyRHy8GAfRMmRZiYjmjkydWEdzuX5QkvWzH9W"
    "ZQCGF6U6c46sF2u9Vfp8i0d5WHIjKoLhew2UDoKLHhN6FsVAaiMA98hmcOR_9kfjUhyc-04tfOkT"
    "h7C32MGHL_5px96Y62OCtUBccJXS0xuPFikVgRB_6JlhqmDF-6wcUZo0P7nDUDabhjnzwmrE14Jo"
    "-zpbpPHojPbV7GmPexT7LTdAfG48pn8U6c01jFcfS1KS3KMHWEltPN9vXsnWHLTGZT2isW3-fLtj"
    "WaaqGJ0sthF2S41IBrwsU62Y9FpfcKuJeraU2AIVv6g4gMhEPHyU7f07R8z4lHxJ_k3_j7tAsIkb"
    "QyaeCUSxLwUtcah6wrgZjbBDzI8hu7LcvpCgQs1TouX75igp2Dazti8lBVSOSqU-235UFza_3bZf"
    "wIdDNID4AKM2FEPusdjA35TiF69LRrAkY3B8wFYMkbDXMol2EQOoMb8eEttOKh_7eIymIZWA5wNm"
    "IOCelCgkZ3vWTkqv5Kw5NoegZLSKxGKRO2306UZ6wKKuopGVwPzcttfwqH7shZTzxioAtPnVOAuQ"
    "hME_V_SX-JeeQ9wyexDmdvyQDabvFuxuwyD-BlFq2M-R4Adt8CgBbWE-FbIYKK4m36zeYanuLysT"
    "Qoeq8iNTy6BzkfdcuWqD3rnNLfITdDsb-nlBmlJp3ncITJCCWMFW0y-k_09Kt5WQ2efwEyKO5WUb"
    "nQWNYkoyCZWFoeajlslpumThWR9TgnGKRQImOYJ7L2G2IgvCI9No4wQP6GjKvSebW9YVY9hE7cKS"
    "Pe8Z4Jp4QkMGJzwLHpr_Idt8_QivQT0acYtbzrbOxgHVxnyar4eXdK7_98FhqaxDoTr8Me8l8UcA"
    "vkMOXvfVbfsAH7YmzAKkelSiEdhyhTc6PvumgFDTvFAwCZ-Y3gsD9Nquv3RUz8MzLVLSA6wP62jz"
    "MEMEPSxnpt25cpnnbsjPWZ0XsvTF-bJc0Wk4LJHQtzA3LA_-WShtQaVjREvZARsdw_LX9_QrZFlj"
    "mkk3Ele4sKc3CjB4bAn2VIDDzHZfjHxz0ODVZYUmcVYWKZHPx32_xLHCglsTYjXw1Ko8lvHe6XPH"
    "Dl4YLY7Gh-YgzlRZZYyuWf7vMsvyROOCdE_fI6hnwkueM9JqDI8vJCkXYZJ1E8pHDeNchyim67lp"
    "5cR4i1nj1K0j-VPps9olXpF4HzvljtKZVTdTSdEDgDAkisUY-c4KjDw4yPyF0-SEVsZXjHijCfim"
    "EpydP8WB2SwDr-dcAo26EsH0YE-SswnxUfvp-UajmneBAG4gqxRiEKmn9PgHEemJ6aM8p6O6-uXE"
    "hqtFUetYSfY1TQHXIboYrYjNcTSITdeezf7g40Vt_TmcanY-haxJwuTVCEi_p06RTMuPYLn2iEaK"
    "_Ot0KaYASCmn8IVdhXGC2ps_KpfOkI84iR6EZX13bfGjiX2ouPrQJeEGmqzqSSXBfFMPBf47XN_J"
    "e7niRqxHyrwM-zatK3ZT6gVPPe4j7hFwUgJYiOoeOt990s_EmGu7d9Rk3ak9_tJ_hUpzJlimBS9G"
    "XnqHYGG2-gPIrFaMQHim5o9ofFydrXbweiAqv4O3T8gEDiVNYEWyFa1IDk6Z3EOiNt6rOPiy5-o5"
    "U8dsaSk9nDXAcUpHz7bvHA_E6odS0WsbgkelBTWSWy3DqdJy9fvtc7N8I4tsxEzLHIFwx5-QETpf"
    "ChUYPCm0PkhkmyB11X-2G50n6hwjzf6Dob37W5WC7z_bBhbSigZw1qWAMYge_w6f-HojBTfY83Il"
    "U8u8pzVkJ17kDb8sMIs";

// ML-DSA-87 seed: SHA-256 of "envoy jwt ML-DSA-87 test key"
const std::string MlDsa87PublicKey =
    "nIUpSWzBVW3L_zlgYDzs7PzhOA4PRO1Z8Htj_IbgX6VMgR2Fv9Vdw-F7pUhMz75kUBOMyxXTW3vp"
    "Bh0hE1Xvzt3CvLMPgtUQ55liQHHBmzJ46YApN_AzrWSV9THI0V4C9gfe2yG47tcWB6oEHqDj0Qxi"
    "Nm4OHK3e8Kp7GB_j2aFtJEvjw9b5FMMRGOLxZJye-zza4pCys5-cZOE9t6gbVMAMhD_XDBd0Qvbe"
    "stpoQH1GrMqkPgl6FHXT5V_CyAhcwkyuRPAoluzZ7NqJjbxUn1z_Gk9pd8S2P0__fbDgshgR_97t"
    "C4n7Gyn__8hydCKhWZaS2K6nZgQOt6SUmkZN0dcdNOjieP4PfsAPyUOPm0oZOFP1duZ9lfHMOCRY"
    "yWVlbGzEMASFiLNxXb_gtIz_wgehV795erEXz5DJK70OzfYpnEg_gYUe_KV-dmYgm5gGG4wZtN84"
    "ix5CggiqrgLaDUJ8rfD-EjOI5t1jJWkFk49Y5mNJYa8BcZWZMvyYyZK-10FxWeTMe1sXQUpft5NW"
    "FL8ZP-ym5rw_VXRUqeoo7UyjPu-oakXdE7I0JzCU653YdYmhEyqjU7W0C75FYAVhqA1S-Iyf8Pf_"
    "_ns7Wa9Fl2pWyvirRaCVuMKW4OZzP5opphb6BL2-7g7vKwQN-Z1SyvO1BoCNTWNngQIpE9zVvXML"
    "5CvHse80lekW3V9PXvlzn7mi-uavRDbT5pqV9zQNZzMgubpdCqrkI9fD4_8kp9B7mqr4wQoSESX4"
    "pr31JmaxXWKOymIcxWrF7wgAoilHddDH1dX83Asxc3zeGPIUUVa2TzL1VYQYr62yqNiG_-TYk9Q0"
    "Ztdlm9V5lhRrTxpXPnIQ7NHuGArbHO717ATSr5V1S6OQM1Qw-6k5lHycwtZFTH-FqIYnQM81DNa9"
    "m5FtQ_xe3gmnfKsAWepp_-0ns8IE7jhDT3Jij1v-Izrk6Z0NSIp_0XQjJbYCj-8IHvqSKwhw5GDX"
    "tBhcKZzmck-6i3J2m2MN5dvOrhAzkhpdHeQZxDyfIJoAPM0VC2kTBsq7nxmZbCQOPsp8F9f7OJ8c"
    "9syQ2Jqe2twfOqCmKT4riMDb3_f7fmaPUzMcBEraeB8zw24BAyIFrmyn_ggIHarVjkSYABfmG5J8"
    "foLr120kTzTyu0SqDTNtKzvisB9r58SNFGkV9QeVH7CTp_7PDxyytWzauNmdeqX6KwYx7NAgrbmT"
    "ufaR_1NhkT47KHubqj-AaGL5jxL8sHlD2bMoOKR0i38LWEeefaCs4aH49wqiTqUFRmwTRxfWpPW7"
    "v6RpOP3fshcS-U7Hx-_-_FJSlEx6lsuwvUhD-RwhObyoND66o89Po5_khQJoo3z3JyQUn-5t8IK9"
    "Gh3dpk1qzpAdkBmFC_8IQ72Ln6-haK3HPtd--qwTUo3vEtgb4v8F6XX832aILaAr6pyM2lG2YBYL"
    "4uuEoZ-pTnVbGu6Ap099c91k77zkUTR49V57ejHkxApiGLO51a_alcwRbJFpLuslfC6JEH-GOQOC"
    "k7AXQdG8AIOYIf2_J39Epx4RttEnHhgYWHIcG5DvggXoh_5eYE7JcTQg2uCo3B07SY0F3NTHvAy4"
    "H4JD8aqrt72FqHTrktBW1LzdbP8okGrdI4oGGi61hLoeopHZz12_b7MZZjM0L92mbt7hoHg8EXBv"
    "-SxigIcAglTEW7Ec2gCfI02ccnHJNo2384Aqi2E3CIuxbJxuEP0x6uoMgRy5S83ARnE125qOcA2b"
    "CPDRWDr-tLsmfWekP3eU98BTKPc1u1wLK_YKOu43gqD6O7Bj-8aiQgZDgXpl44JZ0W4kbsy9m7ir"
    "9m_hy1CiXRy4_FwBBJv8gDKBTOYp2MsELENlfzyntbROym3MA_eo9ZXlCzjNqex0G1VLWM36SF-s"
    "YQVOFZGEV4vX5axfuaLWKeLvalGaLgYj8DaDOBFQjMpv2EgQilyfdh3WwRXKhD7J72yeyw2HUYTh"
    "odCzNCj-IIbGYK_xVBMSokT5rJ-7ffilfxo7IasSHK2hsKSmLatZlA0oPCSyBUHevHWTWrUzla_s"
    "VEgADZRi6zQtfsIxRqfvzs7y7JrK0OGiu4yw5mld3h6NROan-xjg7KK8pzr9kO6E97R2yDzeRudM"
    "9iKZnB9oE116m-xkHguppcpE3kvnzN7aac-xMhGNFkfUgjMCJUWYlOmjo2Q2FCadgWnOBtyrl42Y"
    "121J0Pzoc6wvEOBnY_5xWbUs8cEUEzq6wgi0NIL784tCJ7v7nChAfB-YR2SS2trJF9WsxtP60eFF"
    "HXOd_zIJ_-MBGSwVqaYaAEMRrpWdo901aKvuPphZDZMGzSot_nDWkhj9pyOQCBBk8_-OEfD9j214"
    "H_UrkGGApszzNLDEmZkqTMZgzEl-djGj08FFSJzb2X2cm-WooBaR1xQL8KwFwcz4YsFoO3nBfo86"
    "r_4anZG4x2zhG8lq6ihYXE5rPsU6xdwp53I5rgzTpu7tuLSMALxpT7FDVHgo3Z53oTyH_-JyjLCu"
    "3O7zU6xaMIUxMbKaNvaA1tZGZAOVOrrQF2g2-T2KQEJl8VzjJG2AvDo5BG2YkACJ8pUIEtTkdpM0"
    "_bjQ5VaCTvKiwfrTbDG5RslrhkrkqEpHs4ZKjtH5KG71_rej2JTx2YpBk40ROUKlW3EuGigk_Iw6"
    "ZgOQCo8yx_UoLpENE1uvVTjDCCupLr9PXUwgummoFHQGEsXuaxDM_JR7nSSuDPO45RAWrvOnxjMU"
    "HGUqRHhsA85ntuRSt5xgKmFwjeySXnDSYFZzluZeZhqMayJCZWMVJR9JAy-fLVn9qjQHNQfe5zIG"
    "2UDERY8yuTchT7UbrrUIbZU7wIT6FjoFjDBzkYhlvXFUH6Crm8Vjve0EyiJKRBKS1xWPbrRyoZUp"
    "P21KTSnx7WFPwo8VStB8kuLx_CYZAaes8Cxpu2Gm8lbKZhrv_0p06Z8gK0yprkJl2EhuSnjwRml_"
    "EW-lWMldXWRMqlhuXh3Hcke1aBaWZrnjHBhdhMoVVz6hRPIWFRSxS1-fq0Rm3PXyRkfbyHYfUi7K"
    "9roSyhPOHmfYh_701SHYHjByxbTHUhl28bFduaIEp69mo2lfuKd1zWSc9S8qmFosJVwKRW88FafI"
    "E1IvaMEGfpMV1Y19716QzrXHsHa74hdfPer_qAohCSPdiap15ovYKYok92jZQ_dh_2EFd1jwoKaO"
    "K0HuerGR6zaxCZjaiQXWI1R3z-JA-RitDo06UyDKSfuo9g7JzAi7wS2TXbbHHGnXhKntQp6B3mh-"
    "duPRdaV3miHHaHk2D6iRc9Bvf44jwiil9_pgqdDT_yVl7z-A04vidGbgVGlif-D8ur_gO_vrLr6X"
    "47iNhfzGoah0l7H6pO9CLBIWJkJRafmhBQstERPkFcchwlVTQQgogeVIlrl6U-9n0hPg6wHatH9t"
    "IzCcwhztrXvRjdCQGwzTM-TZaPienNFajNBp";

// Header:  ``{"alg":"ML-DSA-44","typ":"JWT","kid":"mldsa44"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa44 =
    "eyJhbGciOiJNTC1EU0EtNDQiLCJ0eXAiOiJKV1QiLCJraWQiOiJtbGRzYTQ0In0.eyJpc3MiOiJo"
    "dHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSJ9.yRVMp7J26I8bV1P"
    "SRg2QrNTWybpK3EF7a8QYQUE8GOpOmk3Ou-uyJbD5zZCMSkhK5UxYymhf08yuO7jnJ1qM7DVlGyG"
    "zKiQcXMTw8rAkKV-vksZInOwE94LKHFDxdJHEGOctOy56S-k_BxrzrnQr-D-Be7a8SPalivi9ao8"
    "vgCzn-96EwWmgiF2jZF4ubgGq6q8oUDd_FKiCkeT6VzZgQOv5BYrUy-Esi40SuhuzeOgah-rC1_9"
    "GMPXu0oggIPktxW7Cy1ds26R8qlIM6ZSsXuRi8rfh0ABCrP2jHqrJ75UMvC__XFudDPkLL61RYMx"
    "gzw0-Zoggx-Y6AWVh-LggiCm9tHFIlWEiLa9Hvt8e7tj4OTogHI5QldRRbTR4cewFrUvjAK1TKcs"
    "QRwv7yrnAJBBPHZfytAh66tJvSBiyhx-js20sDfEq3UBk231aF15jrEZ0RFPnTkmXpUMBmT-KggQ"
    "k1tYttO4O9UAlcWY_OpI0pgejtSH-pMS6_rVEvBG1p8yiD__jgxOL4ioeFN-ASCycpq--4fBofha"
    "xSkVeiAGyRrIzNJ3v0c_yIm2YuhQ_ozIkq7lES91CecsIY1r8wu99eaOhgrxWJw4SsaRW4HiQILA"
    "SWlOGPE3lbCK2yzZHjb7u7N_E74JZMGmZdYDLGD2mCKhxfoJSAj7YVZJPgn1aU2F9o4IS_g-TJ4n"
    "4sbSe-dWh35gR5eAuoolzj3_VDkq6mSnSWt0l7yWhJKgqPhZBCjj1sNyoHrh_lNzb6YO5hqb51Yr"
    "soDMDxiX7AUJlTFwbdKfFJhkbsij3xQu5FnSxjGGosgs1QWDiip3gnCnFkyOict7qYmAHYJ6-pDX"
    "w8LGclroAZmVY2fHeUcrSRCEfl1F5caFNT2IIdjGFsJ9bQjnVd_IMOeqDAqBo6F3tHkAJ_jyBCeV"
    "h7KDk8vncaFgaAaUQzhiPh3jicQwA4K7YfpOZMTqLdT1YvxJ60QWtev0lsA41tWY_-So31xvROZS"
    "EsOB0F8T9w1tXpkjAq0YZXFw17TnoTqn-XG3v9OeMrQYLl_QUmxdikJGdzIch1rO3AQPfekx5_8r"
    "ioP0LpDaILruMyQ0Gye0xkbkJ680GDcso36TEIp5ZS8arP2q1-_wynrmqXzKtSNlfpecxXEhdNhx"
    "S-XJ6IszAEcSHFIyMWBHRivLOLVoDFjTyq9WW38RtU5UaMO8YABTS-Z5VdngkvMuuTIglHn2ggRM"
    "EZZizleBmf-i8MJVfeirjdZqdr1r1SNXUHb7bXjThBDn_1P0QUj_7uz8qRQ8GdCMziaE3xrSdVf-"
    "-uOHzjNDBKh4nvvwATfKbO0WXbhm0nkXmGJFFRWGFNiFHQKQtmQyfFlzjxVeOEdvcWZQsFqjSKbg"
    "JJ_ZFMVd2t8n3EZZhkH2fRTnjrSIEZY3RAC80YmnGvwZR5DhmMvK-_I-DKdF_0DQ65ZC5HLx_Dt1"
    "-pSIv0GdhsG5Qo516VRdG89MYeYgQFfmTmCyn9O9p0fzGWIXdd63qiFatxej4LFWL7P7muzyAQGO"
    "798iFJUnX6D8MEOboLAcTEZje0qO3rxMI42g50Qk0C62DyssEOOvv5cEN6-Q0p8JGVx5PXnrMwSt"
    "ZAc1XKjPVoB1Gc4LqT_EV8C47dA-sv2ETgT3cYs3_DJIHxKIdNQW7mSQgGxyycmSrcZyaJnKOE-y"
    "Ukf3Tf9wMaUfpTyf5SOSzlxvey7Gm0K0dkyb2UJ4bDmH4-ISmbVv9Dhs2S0EACpz_LhZTTn8KqRT"
    "BMTDxIFAK-Yujk6X2SQ2-L6ZoQDZfur5gd752t4Q28U6-1xsFJ4RgwuP7oTa-PA98c4q-ExNTpi5"
    "l8SS_krj9Bo5wG_HWa7B1K9GRt_dGYO5UQ_Vd6HUEUg1HaMK6C8cXok876b_izl7XZXfzCgqI3y9"
    "8beWRszo5SbSsl-VJfyYBO42Tv1QEiG_rYAQ5ibT3aRmriEm21PKXma5EEJqxn0hK_lZOiiy_WL6"
    "pqXxEFvlYMCQsqHzMCtAxegBJ_2y0QEH5BccFKTiknyNgiSvinoMQCfn8QOpl1-2138EW7xVo1io"
    "WsthDoSh_50IBUCUHvosk5FCzzZPD1SUOjk-VMP5byU6ypNRSztn6AzWYfRK1SqHr4X5_hLyHIck"
    "0uni0UqS2S3aQAaZwbveqFrdHwzMbNN3qyWjvLTSiBVc_zwLYIVRxEt-vshaeRYaWrp-Bfe_XnK1"
    "zdfDkt-cMWrG4ADmkBnBH8ZI4LwhRioYedQdJLMmcD_Q-Ecq9YvgMmgfcmP0kqMHl_AKFy-NbsZ7"
    "3iomNx60ID5WPVtxqy213kk9BguFXH5zFNS-qpOwWbX_zfrS4sN7UVVPF7TirFhdAXB3pYU4C5X2"
    "EPxFNgNbuBGkwP0Tt---A7aK52SP_QDi25KZlogcm_7BOO-FG0jv0c0EAhIP8Rc8qybkl7Rhvna3"
    "b62HZKYiqWiHFXKn-UJel0MVFPsuNk26WA2xv-6LdnJKef-bZXBSK9kSaOeyAEGJcNSPbQHD11wi"
    "nP33O-eqrnZMUldkByjNai1rJ1f-6YW-p7KvQpap0q4-devyNUG_wZoYloFEJU74D15tt2bmeFfZ"
    "iZ05lvPv5X3-3sXmNPLieRTsLNYeddho1atVxZmC1PrkmV7VoUK6Yzdqs9zKsq0x20u7uzvwDCFR"
    "ibMvC1soihhJsvgNvPdCMcNFeyHR8IFmHAG08BWbbRnSXnlSqnffgI2ITAELYPQtYVb11DVIaF3Q"
    "JXlsuk1RoA9LQG6KVXXPingBdPsnj9qnxVJtPN17z1b1gch2f-Z2K1-cPjoxjgqexnqr4R7Cg1St"
    "1OAxRysy6HaoTfoAFUDOi_v4Y8GLdc1DXgeI2W8SUwVt6ms9MTsAspKJ2vqbpNDWHrmKyi7EPYZr"
    "SLlWqCibAG3CF1FKxPoAlGxTmAHUWbXP0lgIed0vfyVQc4MMO-esT9U7efoVgZDaqNuM3NO4fh5V"
    "wGjs7xH0oSIl-oNaPoOYyYkZPwlMNEDHYIU3O--X6QzmrkuGmVJUK1XTXDLKKuO_rfZy5u4LLMSR"
    "RZN2pxia0lm886hDJf-BttTfA87OhiXFdHR6HV9c89BdtcCY0b0R-3p33GRACChQgKi1NWHN8iai"
    "9ytDR2-YILTVZWmqFlZehpqzQ293oFCkySlJeYYCFhojEyc3W7fDy_w4lKSszQkljZWhxtdf5AAA"
    "AAAAAAAAAAAAAABIiNUM";

// Header:  ``{"alg":"ML-DSA-65","typ":"JWT","kid":"mldsa65"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa65 =
    "eyJhbGciOiJNTC1EU0EtNjUiLCJ0eXAiOiJKV1QiLCJraWQiOiJtbGRzYTY1In0.eyJpc3MiOiJo"
    "dHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSJ9.XcZy2CjpDXIUatV"
    "FdzQyPUUE0Svsu2yeEXmEKZ6I9jqJoUqEhrv5-7Z9FVW772iyEAVeLLwasmkEkHuYSF7MpwlzRaD"
    "mG67arB-ZFY1_QNMlAKEZdn_jsym2BNS9faiDjup0ESmmArOHLmoKoo-Gf7TvUc8Ffc8GUj1dGAa"
    "3mLRCKrNLyVpUNU5UjHe_aYymMhk5GU2Y3izjpxEs0mEQT8Hsfa08jKQs4diV-SftgpPzzWQN2cJ"
    "-DylD9JW6kzBsBYjLt0mDef7pOVDj1NaCmM1E5N6DK6Y60uKp_h9uZOHlfeJIRLNYrySFQRgONPx"
    "xIpdXjNgOqfkaGcUQIgthSRBYaOGLKeGepFUXllFiXhX_mWz4p8BQyNPx-WLzY1CVddHF1t1cJYW"
    "GmvACx-bLDhMv6POgA9ECvMfCRYC16R3oTUCDOFVpx70DCF83FZkD76vAxrhE5pyzfz6BrR2DZOe"
    "IWQTosGagoIAsIB9MKaW2SPZnWhIpOB9_1FzRZtBBB2fP4slII13FfhCnateNr70jzo0fL3mp2ng"
    "WYRZllaG8fiwiAml2SNn1UxM-uqbmoETdX8WMXCxBrAPE-ndDv_BzJXYt_wn1zB_Ktqg--lxVAai"
    "orwxG1iaZ_I-O88x3ZSov9WYX6mHFszIMqxYk_JtlPALpGSbURB6jhcjIyZikWhq22kc_JsK0ezc"
    "1P2rhcBkVclSSpjEm8_OOjf6rhUArau9Y5p-22aCxjl41jo2Z6JlOyflnsrZqR2TLKbOvW4mxYeG"
    "5Mjq5bT2MjjWK9_IuKXp2XGolpTLGHUJVeDFwJqMjkoi_rINpaHBl7pVZCI9TF6G29WdP9553h7s"
    "nY-tjt-_MUXZBuSz0HTrH5-Jw7xVoiSxRGq8zYjueHeLJoSMEZXZV7pIJ_0IiQFSnyUHeS_LVXou"
    "MIj8SI9d6tu9K1PJx6nSZKBMkBL2AeIFHmZ8QOxMmfhSca7GLylMr63NocJwvhB6OJWr16vlpfSV"
    "S8oCMol5vmK2m8W39_SppkFJ0RIaihZcDt_Eqa13Dkrc3SRRYWSn3JQzWDyjkCyVrOa5zBf_bDo5"
    "CahURS8jdvo5b3IGx21JLzVt6WzSp8JeN4KLMW53Psi72pCQhFv_oU40esBvADEPfGJHoOyLMRjO"
    "hLjWuwvdPZo3wmnjp9Y6RKF8a7Va5mb-UDLYbPnv68mJ2m13_Aqghrx3PwTkyp0GYffcAgGIT6eY"
    "f62qQwTXJsAkwallajIwG6sGGXXF3JHPHNgoYUf5d8oA_vmfp4Mcv_PGDTMDuEm2f3zUkFvZadph"
    "RGVm7l_egCTlru3i5vIdlGMGHGPdv6SuRhudkvBrF-c-K-tz2Vo2zIJfkFMX82lNn6TRhxWmsGsi"
    "FgU1b1PyldOc5WrKr40xqacWhZzF9qFF1BnF_zxuc6aDvMct3Cig20fLGdD-ab2IHRaCyF-mJ18l"
    "wJ6Krfb1bEF2B-8AFlPhVaEZ1wE07uOjDM9itxYhnimHEd148gQCahm98CSDhilPyMRD3F2KULUy"
    "BJZI_wUR8L4j_FQ-rnMW_oHUGmidvbasoz46TmZwfD5nwk741KPZWZM41QwXgqnxOapslgx7cP9x"
    "CRWqGUAN6r2CccYjvxWJbKx7uIyTsyfJXuf0kllfQB5GTbcov_H8HU0ryVIXmhSE3qMxOHsZ8uDU"
    "m0hf9wyb6lmtvg0LJ51435-ujSjbp-EU-rFOb1mRVuFs0OfH5PyUGVYAjC5ynDG9HvzPNGS2Hz53"
    "KPcyarcyCZRa54yD3Kx63JElvVeVh2KY3Vk_ZmqDnPkAesva21pDcjXe0E0JCw9zowoPW2iWu1FN"
    "ZzntyJiZgHaiOHmzo9nj4kbDAjpldtdtdli-GF3soFFDxuCsvv-K1HEVveYQwhp2qUsUhUpOpGQ2"
    "fS5zOghpFzoGmIT3Bo6bUi39eHi3r9u13bfOvXr4PC1Lv9cYq9nWdlpZ-O4aQb9SjswsP9XqaITU"
    "Y-vtzkXTDPNR9o4uSHg5XpT6H-zzE7KVlbM1AC8yYQ0H3uI1p8zeeQnsRO5Xd0Z2OJlEyKIqZwrR"
    "qdJVMZACCY19WZRXaA2CWt4yAai-nojx1ezZufqQYsccmOwT-9sADo2oOFNHV9daFJvU3UirvJCv"
    "5iMOfpehDdxFl5cZ8he3ecvivZ8typLYESZa2HdPG3w58DVJ0rr9zC2dBq3GMrA_Z4Zxb5cvMThq"
    "A9KpnnBl7iqaF6DkS82_LT1nGjIDFhHJ2zqfo0WuYQ9f1Nw7DWOrQVFnMhc4qsXP2JKmHbFXr99j"
    "uZrtY7OTkjwF6k5hzLDzomaFKwxBlpOUTkjbaG-O8JMEEchLpnUu4qNE7wY8QfjUDdxqhH7HGMAN"
    "6b2SQnjf50i74z6JSs6DCuzwNLmQBmcQVuTmvJLzsHKop-VPh7gfHmFU-hJSgJoHwA0pDp8Rmw-K"
    "EQINfdHLRk3bibsK22aueVTL1p2z3Tbbc7lFGOQ_GNz2H8iVEOzfmgLPW6-ssUmZaOMT4bj5E19A"
    "-vNRtDyGuG2WFEwlIh4FDT26plsNf_BeCWwez75sMoBj7FMT8bZupNGl90ly9vQJdYIShuh4rpcZ"
    "dQxOi16IOdUw8DFZnv9Xw9ichC0l0i05vFEsKYbUvFQKOs9-jOIWf6VeAZjWviFMHgH1x7iQgrPx"
    "Zey25x141hdYdBBuvwbH4t810kI8d0dFcSgYeRF1_gBKSa8VLeTMG3bP9FHqrKulMWvxLJJw6Ccy"
    "afg30PQHIR_stYqZk7rD2iyq1_5HMLXf8c20mOa-_bbhuvcDnH0ofN2EUqZ0lnskhTKRae-m2Yom"
    "Ptzrmuna9n4x3lcCric5uiIgZd-DHBi3LCGAKMfOV6Y7DfzLIswCJnjquAfkZDpoWzTeegbvHTny"
    "gnhjaJCCz9QMGp8geAcPN5Iq2yKpkmuy65fIId29B6up5rQhiIkf1NaGq9bsuM2sUY_lq8noIuH4"
    "_EKUY-pBobxs-Ag3OPiUimCdftPRD0aAf3basYpYPtDq4KwAo8i9dAcRMG-_zcX6lI9HwMWqux0q"
    "gChFzfpw1YmlCL5av3RZqIqjLJnXi31rZZ3j3dxA5VfXCOjWht3iJ5_7jlrJFeNBBmNig5449bZx"
    "dRqqON_QcIb5UU6FLy_2NZzhKBEyYFBuHFwPo03fJ7OjQ84iYKHCL2-YRRTT1XJtgvH2nGZdrPUM"
    "Xno9n3KO0SGsYRAYcjaiwALq1aRr15Fxv9ku2-PRH8Wk5nNqNWgEFlaAZA0a5PfnaghpdorkICBs"
    "uCuGQLXFJvFaThWhPrdMibXsv9lzJPIfHAqYL5y-F59sDhQnvbmKIsxv1WjA1-RW0lndylDFjcI1"
    "M4VAEt-FojKXc4-WA881-Jbk1XxKccBDpqHnhvfnVD64xLiDFIO0pQ-ZEYI-2VU1GAyPV2LZwfd5"
    "X6VfWWbGLrkoeEIdvfllIMHCInZMPWcuwZIaCSt3AqG6BMRXF6X_yKiuAXWJExDrszYBoegEAhE9"
    "LrD-Hkkp09jMq3qHtgi_019DjUs0RdwMOniXKfselShpAfu-TcAsr9FOXpj0lm1L9FbcihdG81Ui"
    "jgt6I48RR3M75st3Lr1qfcYFpwO60ag-M9Q2GKl-ZhtolIETjWIrHADXwFBTQ1380EgIlkj_lWCN"
    "4ryG5r2i9_wxwgpupxNiPMADqSlbRdO1wXVvZPInFgYdPpW40Lsq6-0CBzjwWnrWBWnqATKr012d"
    "LyUdoykwvb2WW99d2QlunNb2WOkT3u64HTxZ1xD_BRt7wfHUztVwROXOLiVC_voAZsJd0WXyLoSq"
    "0EcoSAoT6sipoYznZpzDBkJXvH24GtW4zBr8zX6PfRGx2CeBtb9aE9GpGHlKvnz52Hsj-yTsVQbW"
    "2nE8BnTxsE_fTL4OBVHurvLZhQItC9RWkCD-EdrXIcLXgPhDXxlVN_HWOwkgd5hLwFyM4tBjsl9V"
    "rqJ6vW66uJFn4aL-Tqkff7ZF2wv210xtC4LDeVQMZqh-z0s1sep5T90DAd_clJ1kOGzZj6UpBYVh"
    "fUh_oNKXyl3Gi-QXab5Xe_W3Jc9wnSKb3fZ6AJjdwWIY2Pu6JxlzEHlxXfakjZD7pXXIKFncQEKq"
    "28A-g923t33R4eSf-MkweonrXbpqxKNNXxvNGIoOBkhuBEOtJezCS0jYYmXCIgKuCSyq2-4f15op"
    "DHbidXLK6vIerUR9wpGtQkdDV0A7bYyJj-CmYKvzVBt68ZfwJCcDainUCVDOuEQZEtlzZC8rOieF"
    "Yn-BHNkH4X9pwpR3oxi3Si2b_wN1H7kLbxndx9Ovs_euGlTt26PhHvOA6KesmTk9jbJXM0tkAQlK"
    "Xrd7kYmiFn6ChzfIbIiMxRqO6zNbbFDU8S1uNElRznNTaAAAAAAAAAAAACRAYIigu";

// Header:  ``{"alg":"ML-DSA-87","typ":"JWT","kid":"mldsa87"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa87 =
    "eyJhbGciOiJNTC1EU0EtODciLCJ0eXAiOiJKV1QiLCJraWQiOiJtbGRzYTg3In0.eyJpc3MiOiJo"
    "dHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSJ9.byKPAJMM4jFkVfR"
    "SN2FHu3XGaSgL8zZrF2THN05sl-FIGZrShep3a2RTBCWMAZ5CooTxwaM89GqKUJVNIt7XNlLT1IU"
    "HiSOji5wnz6-9pi87w7ZZ6T7VlbchwFnw132qpOGbMQxOJ0GMu1eMi0rPS_JAstpdIgDY7TrG4rQ"
    "M0PG46p8MEkzptgcezOpWSincew0Yn4zCmQuYNVRuo2iZDpfVr8Mxb4mL2Ey_1llyVEBr9CakjJB"
    "K_OXboSpkoteN4uiHXEEGBjKCo0FLuKXEltjwxXJtzvxQngp5itq8xDvcM_C3aZIf7ATSC-PGkU_"
    "k-Rl1xrmrUnfiDE4bNJVO2ymgGm8LGO-zu8-UPhaJpqW12jCndJDxQ-yNbb931XiTnno0AQ7zAhv"
    "5Pp-_1HXljI3O3rRsWO7lWoqF6oDrwtoG98umvEJ58-gH68umVyZi9Wl-oXZPLY-xifP0Y0xPrk2"
    "EHXpDRf0yoCaNaWCIw3SJyq30eeVvULR5CoQ-MX2kEaXqelRSU1DgRfsRuEAMQnxjDgHfR34pl2z"
    "a4_nI4D-QVIFCu13OuCfoz4KrNbWrkpzwHb1iQtnPb9mvZ6O-RycxwlOp5_fGltw8ycoK1yIHGWD"
    "EPhn6Sk_CydgXiwENRMpJD_ihKoJ49TmjFnZ2hB4h4QDGb2hKP5GN34OnGoNjDeE5QhrXwksbYoy"
    "5ApclpdvLYZSMY1F7fCYoULsn1FM6iMRcTHM4WEb516T3aJpgrrEEjAHyVfkkC2XPDV8pe-flbuY"
    "iNoHBJQAIQDfG4ANsqSGCo4YgMtzA4cOAmxuJ-KfGarrqG1RQLBkkhxUAHxcWuUl2v7Uw2Luviex"
    "Gbd5LdqK1gDvcF3amUYqvngys3EsGNVuAU8FvqQNHZLLcFDvOSkgZ5kl_T31vg7TZ-WuoSGIpdP4"
    "SHaUF7YCDIXuA6-hxgnOEwkF6qFRnMbzX8PLNEvav0b1jeTKjUkDLbTN2LrJP1zkCQ5g6VEMFyeq"
    "FgehfHb7J6Yw19jwYFFH8zHgA_swUpF1xrqg8mfUIEN9al3bPAaSs57yV4Xed2ddijA8KgYFXdfq"
    "1sSUatdcNzq6MLes97UpfxyhOPG-jXNwzyEmCaMzIManypYqwTUMyUKbqcAmr-RccRl-idA6JSme"
    "reTCOD7AgNFQtQ9yhRxA25KD59jIM5NSjX0BXul22QAEp6HEa1PohOETFqtScejNOG4c8NF_fbRW"
    "aDyBhOqjR0PtsqHfsU7VpYAE8JIEeEfO-b28ZSRnIpgsNWO19EbjPdp-Ys8krrZgJB64OECTM01R"
    "Uhfmc8t2Kc7BKWnsR1FBV5KbKcH4MqB-RokEGwxQRCuw10eFiFn2QrZp7mMep1Tl_F-h-fYRMjUp"
    "9-SSwXcjNus4Xat6kSlinU7B3Yu6H6fCeOj2ZZgYxauBhj9CrdLwbSkr90rgrGpW749f-QBs85ov"
    "IuAb98jAWnxeavgKXNgcwG9ZpoCAg9QSG78YuvK_bUuGhCwYxvVc1_n9UBpx0cE1pSPNeCxwvolg"
    "IXvLND85KpXOAtnPlXc4tYtF8s1vINGZaA6Vc5tLz0kVIgYd0X2GL9HeIHCAQWi_NIBbZZj5w2TG"
    "oWV37jNZsywVuQWWPhgAvumNLSUHqpzaGe6m-yqLEjVbailx3t3Xhqz5cp4p-_CppilYXwDPT9re"
    "RNnYJ_rr2TkHNLA5uYTaezms0vB7GdUgsr7V6fOu5VRGG3gIF6ZDPRllCLnwVxv75n9jGxjaZ2Tb"
    "wSF1FdML-GRII2IHA07XmI9sS8FRIKduc82DybYOvGkOiGyQJdTHcAha8nGRwGxHO7Tu6RHdNy1n"
    "VWC3gZUsJPRRxKIBbM7KM8tf_jCpBp5svJXo7PquwRu1pHGNZREEo4fpEnQKZGkmXvghPStHct8u"
    "zo1Prt0L4C9f5ObYFGhNUWXExMlkptYRvaIcV3hje2LBKSqzECk0bAPKevcmN6OJnbMwOc_yzTEt"
    "7Ag69sAh6bTC696D2eOWj-1yIQ3g7kEhx3g6xzq-wMHDqK_-D5_ZQbuLLN-2VXCmAw2qLO8uIi-T"
    "weghJYVlN26WsxdI82TvNfU_Al-hpTbD7hD66Itk-opxyv1RMz34u5JMcYJQjCmoPFARqv-gdtJr"
    "94IQPUfgocuM1Rz50HGvIdm0JvmsxZ9zVuzxfdKpF3JvIrBarNyoaQnAAeRckrun66_mcKJsLoQt"
    "beEHmwdYQnaFp0EpXI1KxeMWyzX2uQFeQeNBGIgBN8b_B3z2dKi1LJHtJSmRluIu_tp_NuTOrtyj"
    "A2-PtoeVn1gO4-exSVL2oI6v5Lbm_vcCl2FFdA8ElLRkbicnzmgvQAYvCYkQLR993LosCxVK4rqQ"
    "9tmDYMWZT5y57Sx5OGt2WHKxK2YApouAsknZmCITxOuvr_PZNcCCZThyvKkCdUHQaW0CsOmyR9n-"
    "nN2tOwkPcILl4rpgS0fcBJ98nmBv7Kvwlj1TWGn7JVsu08nYdj8r8Lp_BynPqfqmEqdhe4Thcu5B"
    "shu1Zc3YLY5JvTLG93P8SIZhD8HEfZ6iBfnaUS1I4mOdg9tpHC2D7qsAFrdONFeTbDnxRFVl2yfn"
    "aEHoD14621z9LeAxa7J2ROcn5Gq4wj9ph2h3W4dwe1gPJl-RE_4B7idyPNFyYp87W85z6pgCAnLe"
    "rtQksctd2xoXXAzxu9sirkphM6pWyi8WMDVMtQkPs6ggt8ETyPyOXl15kQJAY1JgWgHQdxuTMd6-"
    "W5llg3Dnc9-XmYChcMo8PTFzhGlkHRhuqIhvDk-oDVd7GwJZgwPhd8PwAGgnqj2QJH2Lyagqe2hs"
    "dZacv5F4nYKclZ3Bgbi7maus_oPu5I5fnyEU_QHl06VDeB0G97IfEeK52nufE5fIxcI1m0LABSku"
    "66tiAsBrmU1BcifvS_P5L9AOL-kUlZd-72gm4NvCIqZ3FEBSoO72j3APWJJGBKBAFt9DXbm3gjhr"
    "RR9VsXDd1ipq0f1mk9Dif_v5IznFSwidbCGBPMjiqKoLgw4IrZh6sENiv13-pCXD0YUUNovS73o1"
    "TqBQsS8O0W7ZceHI-hh-F8qBT5G4kIMR68QwAl9xSxM4VM3CPk5oxUbsACZUTV9otHjYk7_Py68S"
    "v8vJgc-1xPgc1jPMn8jMHbk-zCaYhTuv-7O5e_DbXBU5X--DmZveTy6otbCWE6iiFWtcHzhMFuwD"
    "PUZCyFEWTQ0QKrAIrMOmUwpu4q229Kx595hyTG7lLWjohRTKhr-iBbppqX7hpiu1E0qYX8q5rQVi"
    "KNNalPEdPxD5MO6H5Wkb-eEv-fRW0jCf3-8ZZjSEC5qERvYu4zN4jOFSRRgbQ_8h2r148RzOZx1R"
    "ALn7cHp0Pmvv7D-JyB1ky7YnfkbTbWPC_apE8SXvUy1ygFrx8h82FHF0EsWGEz7Lp8mEYBGtEyJ5"
    "oC_z1mWlzn6mGQY92GI2Gr6qZzj1iwM1xpEBOx4b4ph99tiHcIgFX_bNNTEWcRdg452xY1OCPGN7"
    "hmSKtqUzA7lIKw-CpNu6Wfb4nOS-gLtCJ5UHImUo7Hs7tvyJdGeH6nJE4uXIhNVIRvVf49YMURjm"
    "qjd2ZdvyAyN27A6yRwxM3yZ5uNwfcMneiVt3tNEtW3FpTCkk00lX8PoaPmWq1W_5-Fr0napQzFJa"
    "ntN8Az_VRi01aMX1GVZLKFVhd7Wj9omBKkmeTDySEBRD0ATyLcZq9llj0GsTFN3_XAabbvLSrkYT"
    "Xihd5Hn6ZXgWKx9UIB5idfOVwr-keUMoT8q61B-a4zXKyBBGrWUhndvwUMCpC95QOEQJZLiUKm00"
    "mwfdAWp7d9a7M9ReaMrTvTzW-1aVmac5RqorLopzOt7OJCcKrt_1nHP4tcICDSkryFfkjiZLJsIO"
    "J0hCWbgu_naGQMeNPMbkKNbb56zzfFxJxwSQ_Sy7PYNg92vp9HL9TPrf6YTD9jFHcJ9uo6IlYqkZ"
    "y3OxZZ5bGUqawEARlqR95za8DIRFf3OULpIVb9yNEXmQ20V8HKipdvF5vu8F4jTiznROgm9kdrZm"
    "Y499qqH2hcdKz9ah8b7kGeDhqPYd1tkIXSjj9H_bAJm0ceSSfUjFl7R9puGN5kl-Uz0vwxBMj9LW"
    "5SK_iXxzTszL361GClEJyCbIyogQUMAKaiJcJ3DTBQ6hWi5XhuPHTo_wIgNIT-wKOdEUgESUrYAO"
    "hFAcOrzJ5JLIc9hJTt4R4z9yaRd_y7A2N_lToT31ETq6xiTjJa4WIlYTRbYP1AmcjqfN2_t6USGp"
    "MdQd4EVYoSVuhwv355AIz-Wo0ey5Ty8YI9fNHJ_2bYYCPYD81mU68_5EPaE3QVXkqytOTMQGPMoX"
    "uXzFxJUey48B0A3764gm_JRfQt-uiw43zbsM6S21VdcaweA4cgEnnBe4VcDqtH8j2qbmKoehgnKZ"
    "60vmTtrQvk107VEljHibD82HN_O6RZEbu56HYbvK7C3nM8dVUY1waudqrAyJRw2c9mZ5CBy4Dd3w"
    "kZ2usxMVDpXmYc-XewWq4w3arcDzRZsDZmXH4cAHjjfPHmtB5rgT3c1jpSgipoZK1t6Yc77NmcYa"
    "iBoTm62YhTf_TY6sY0chfSwj5f17hwdGMaGmC-hB-0tVBUS_katOmZ5N0E4cLxc_Br2cFFc-x__p"
    "DyKLOKE8AjTOEGloW6etY9dix7-87VPPtMQmjhJqQLmbBusEaw3WA8fiYImobWgdR3DmTYIVc1ic"
    "77xHLFQDocTAb7xolG85s2Apz6j_xjdeqSuCfHaxhTBYvs0hnxmgoY-cHOOlu3szP5tiadUev_fg"
    "1QzAWnffKcJoXumjD22qaNdhh4ZQEDNTWuEUR2MhqTQtyofVkhyxc4f6q76FGpvp9L4wkcFRIjuf"
    "DuJ2CwDeavDXGHDXA_u_6dhbyZUHGmwba2Q3KypY0wtdpE52d6YlWyINzfqUMeQocmsZtola8foO"
    "T7QDq4XA4rOjCFha2TMzwqWOI0ocXDPisPiq3qK_cMQulOCC3FZQ1kL7HywHjQ5F0o3tdS0_sQDU"
    "nKnCi5cDtzsbEun505JAJ4aKgOedBC5sAGnua89MLMDWSUPTrYjTqR2JJnD_sGrUVidyWF6ovbS4"
    "DyInc-21hF03V92IBFc9RvYTD5wrAd1wjwEOHLRVNJwDuMvjpEEbsFCZP7fZpsS4QmdNHXKdAM0I"
    "nzR6kYmyzpe9LZtrLKCxu22IyEAaIcbRnwuvKzv2A3XQ1RMq0Cg-x7UU25aLp9sufL9VOoWmhRe8"
    "S232e3iAenYOuhMHT8eed5AJMS1rd6rFTAs1GmX4FhHs7JxNkiuFn4dKF6RPvbtqDhUrpcNJ1Edc"
    "0v-5GOFX1TS_w2o5oAJlyZsupkI0V2udrLrZr8QKOqyGoime1bWNyvlow19bHOhNc0q4inojk0yG"
    "JRd1fNaONiCEEW3vm8Gd-L35AePpFdrXJNIF6etwOb69otEP4r96xR-pb_P5evuYS3SoDGXC3sSt"
    "eA3-ZZ7NvMdgmPqq0uch2himvLs29ybU2kFQWfC-tqoNcYkUCk3X3F6sSz8XUKEfzEr4OkDCwZn8"
    "rU_sk8sa-0xuYaoPwH8FXVojhTITz_f62kuy5elqP3dCWdQsBWdyFQkDOoLF9OoC7bmLvPOI5Z6P"
    "E1jgttL8pVWytJqPJA0_6IjMeIXBqMo3SVVF3QH5zNNXsEJWJLAzgHFJcp1ESMbBJVHIHriYPQqu"
    "COT5YyUISsjpcGOS-Ryn4mm5oPyyWPezKlYcMvkrHevgnExf9LNNTWSkw5r2BpnroGZ-wnVXMBSZ"
    "GjMzEXMEGum3Y7Y57tzcV-eXsyGtt8Twncn9KdKc_bcVgOzgRocAqMOvETGljEbJNpYENUGsDTYn"
    "48bEHY2beKM7mMDt-CAxdShO3ceYuXhExixHf791ubOtvcns5GjYEJ3KbYDN8Qj6cAHv7CeUqAvH"
    "NkhV2i8r2qiat7Bd22WbspI1I2JF50O7E2Oe2xCEQtW8CG7QTe9DkeUDr9jinjHyY5QvGMEzneHF"
    "SdwJAuJSats1PKy1TFx4oqQ_I-EH10HeL1oKIlmVvhZrT-jdZZqvE0PH8AQcIExtASEpcZW_D6wk"
    "oL254g4q1ye4MQYqQsL7XGidOZX7B5fT-FhdHb3yuuNgLJ0Rqj7EAAAAAAAAAAAAFDRokKzQ8Qg";

// Header:  ``{"alg":"ML-DSA-65","typ":"JWT"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa65NoKid =
    "eyJhbGciOiJNTC1EU0EtNjUiLCJ0eXAiOiJKV1QifQ.eyJpc3MiOiJodHRwczovL2V4YW1wbGUuY"
    "29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSJ9.0r-OKsCwdecwt2omXY41wEUWSmA17Opsf3zM"
    "RXI8w-VUx4BxPxiVUe9AZLu5DVupMLemw36UQdX5Lew22F8LDEBx2CP6rNRq4r1yNWQtOTwQ9nYC"
    "NQGNg2vwXIoBalYptPlfuySmNdYlzRS16LfI4eKu-5ob4wtG0adVcHvchFM4RF6574aW0Gdkyrg2"
    "1NW5GoKeH-SUN50Xyp3Zv3yh5K48UxsbP2p6KTC5mdtw47mZmVr0BecDvaScmGeWtlfCI040g9GJ"
    "0H2SGLdRAb00dbR-Qgz4MM4yScAIpofwTTD4q8Vx5FwB8nKa3UwKIUmdES3UMLALmpWegFGhLcQs"
    "NNejzYYw70hHbcVTaYDpIZFxlP1NMLedPr8tn51Z49IgMvPRmHdPPCXse2QFrc8xmYTFOfEP-lTP"
    "sv7GH-M3ECwJM8pc11Q10vg62AL1adeS9S4bsGtmmb2TjqmtjIqjj8nWuNzq_8HvVTcTxBWTNgna"
    "zp27uK9Kice3pVFwDCyuFZxrSPknj7RVUiHeC24ruyXqnnJf_7aexbbz-kDDUvbD5j8Pb98eQw4-"
    "j_Qs8F2zcthMKsjF8GVzeYxWZttcHmj76-lKmHE27pEBgOqNwTXdR6RiFDB6O_sVtWBZhZlKfz2F"
    "Tq7d0rqrzygc-OuFD65rjbAb3eo4TamS1VgvBPMoaHf32suB_gCeAKO27jztuWwxy9zZhLWtR-to"
    "yfYyGL3l9d2lNdoZQJkrT51LbRPz08LmNrDgnc9xgefyTyrpcfU4ds6OeR2G7PhKcdCRxL2oeQ7H"
    "SSF67-l-qVGwz0NJn6yhHDezTZuN9TD2K_G-D75mX3GxPta1Q61K7oK9PUjSvZriUkxeNfJJKdyi"
    "vau4TXW3R8pmtrgAFW5M5Z4yZ-1UXbTLT0aLUxZ1-I7as-sR3CUKZAeXMJFZPNcR_rja8_qFpsH2"
    "f34dSufnozUzLqayrH0h7rH5WmRDJJyJguBKWibYk9NgJzfsJPfLPI4aAAf313Xu-keRqR7DJfOO"
    "KI-9WjAR8jpB5lUdBJyfX3QXHbvvdTJgmAMrlr91CWOuwPfL8TABLe6zB-cfmH1Z-4p_qP05ybDB"
    "2ipbfjz58AAGeTVlLEDG7lpfJaV8-B2xCfVQRtnlK-22zwMFDgatEvjWwWT2L6rFCrw9L-hGkBz2"
    "RQh33bG84rcFGKyxnK6RgOZniphr8p9FvFr0TZgkxfwR3LTEja76LUGrsgbQ8jHhjbA8GF0k5_PN"
    "1TY8I_kXXT0OVCkobjoKEx920wX9LFHoNmojIkRn7QhwBr_ht8rbGd0mKTUG7684yC6cv-XldEqx"
    "pvSKBzj6vS8TC1GjqRYnE84xPe1tyZOKTBhjTeGmYadbUPFlLHeR2YB0ZEWUudo9FYD6lFH5tH5y"
    "GeJo7D8sWGniJ5rtJ6rmPhTSigl0slHYBtyWZEanh6SSWzEDWHdbA3-lXcTDoGjYEGmsm7OWIPIG"
    "9YglES5G8YUqlO-l8b48b7ZxdWxgok_ShXk5eK5ZfW_mBytYOCuYORpnkqkha9FAIHRwSek2S3X_"
    "abIiUYf91YxZQg7w96tFGueWnCGMBRg4CakgDQkxcLU8oOaXZcBzFnQcCex2sd7Na_zLM-R161e7"
    "jXNijJFhv8rwrPz6zgDRT3zoWqWVuOsgCI1rTBDr02x82b8LLSQACG4hVUjVWc6cv1w0qi70l4yU"
    "mYmpp49sHSHqhXQSPSs0KUw4ov8fBluyh56J2A-d7iLIXhSBbhLAq8JP6hXUuw2xOXs6zn5y-iHa"
    "rlFScwUgYRgFFoVkmOja1dv2Gk2t0k5eiOJRafYmRNj7bHN4anoN64ZsnOD9l3HAaKapuF7FsM4v"
    "kFFE-LHsTa-8pA-SCt7bEkpygssOMIwN9gEMBLTwf9EBQPSpjPKWxp76kgZicWMQL6LZk3zFZLFO"
    "KBClJQKPdHoLX1tnsR8I_bNBp7nExbSlvju7a6Dtbwvxur0238WePD9jkzVB1FUDP9uQTTgbqNnQ"
    "YkYfzGjnedjVoRbFJeH76ZZSvJJYDYnOaAbezSWkPb9NKVfwI-0Fd_2IxVhBpkOwWEjayfFCYPpD"
    "B-btsjN0-T6LiLKipbA8e9OgFckID9wpRidFarNqHxFzEQAGID0IvIPPKjk-yZK4nqqPVAw2vM7Q"
    "a79WeWMk61FtMOiOdSgRYJCUsZJbc6HYDqKf9s3a_7yC5uNnGU7SuM070WuHwR5sA9eEPhXjzpLB"
    "yGSp3qdZcmvJTnPdcZCk-J9RIvy2HYwg5fW0RUcI1P1drs3IwtxUS4cFegaKWxyYk4IAqcrH4mPE"
    "PvrpCJ1KgdE-mAeEP8hUO9pbosjV5Qcgwnq6olhiKiRRmunA1OQhFwuxM5Ujmd7Vt5BXSPhmf1gX"
    "qB6o3EGVSlaSf4Fa4W5RvoOzWZbYcr1Fm_OEIXCJS2j-kEdQ97iwnjLswzFveY7UtuLQSijvQp0Z"
    "diINQIPvfx3UOEsgjFgn4PjA9rLuCXjzqbUiJL8AeTNUmheY-0KP6UQA3GgIyhqZxNJheMoZYqO2"
    "VLqhqSk8lnHLQPKFcrDRFm4boaIHCGSzYcV0ToKTjSZgaIFJLC1XxOrPptNfcOQ3MopXnnhEE2Bs"
    "hcVj7pVlwhZWXL6VtKazr4etEE-GKad01MwVDz1JnTp1hIgG9Vza76biYVjZ3030RMB8QvThoiCY"
    "GB6d30UYkOqw7xbz_RM3bfFY8hhVZi1fbJqX6BsmaZClN2jSBP6ph8Z05OgUdnFU2r-kMgWbvhbI"
    "Zgp-gEseE0WF9b9SxhxnTFTCuL84RSAnW4OANaexN24iGZ0WZWeOAVurDJinnnmvYQojmb8ibsxN"
    "d0cQpszcIBZNzfODqg8LsgBt1VmttbRYraxmLyzbUkqlAsdPeSfQ5acIhTcK5Lu1qHuF4oZSZP_Q"
    "ZomlSUs8axEN6DbGgAJlEk0Mw7ZdyIrMKpQ1nSDMtXWtD5gFHvjwe9HLud2wsR1v6DFd2WPHQ96D"
    "_Nhy5h67bvTHVX4jzyxQX_tCiaX9qr7wP3s-P6lv4drPFuYdIehOe4PTJMszxhj9KNyQjXdbP52h"
    "y4teKnKZfpSpObeS3dwv2Drzxz8frgdJMnNLvWXW3EoJEntptKkifdqfmfETu6vgct2rzUq7V-jO"
    "lkvQtF7Gx2bCr4guGnNze0vbTgkmV-4ffeOhud_LW6KtPQUPH51WLLMue1WSgK_WiBZoZwwglwcV"
    "sa0-e0uD_0tteN5QYKJHR9eF1NyoK1a-XUY9ETIOi9tcshycPSOb1BGJDFXzFgVTh__TvBgZtyJX"
    "ifEIraYpL3wWNsP1Co4fR8HrWSpcRgcOqwX7HlltURAwoRBuxFq3kxm6eHVxVuAvqVvzS1PUVMu0"
    "qFmUlRPq37nTU0WJ9wWN7NO4pErESfHRCXPR0vRI-CyBlf-Z4XRkz5FDsSsi46aRqAJ3iSRbreBu"
    "JPqOHhYRr__LYxPNQ0-XgMfzh099otBcCpKwHPVMjfePks3L7wbl6fInVd2uoU2dd0-6UL9jxKV8"
    "UiX0jdvDljuwAsVkhIV5fbbb_gFscrXW5SMCFvq8G-cXOjdLEPuQQOBewFPtp7qc5Smdy-U6K7P3"
    "d48ReOlJsoeSuQH8o8iRw0SGxKAKWC_lX03ynlCmIeDNXLmHhnhWnI8LYNLuR_Q_K0SgpklooR7a"
    "J_OGAKESVS1BAlidvUuyve9CuWA3jegWF-7xpM0E9zkI8mX7wlIKl7BU2DPL6ZEZzA3S4oRRtxrz"
    "FAh3b6izQnWSX0p6t_U0QO7X-LhhUGhZFOPfZaaqcOi2LBziDarmInQ5-JnyST0LIN80-v1mqC2n"
    "Jk8cewIYY2k7wXTC6pWjy6KKWe70sT7EEfbD3bvd3CtUXyy4M0GM8WgpnX0PNpodSwQKalfL9xP9"
    "S-8shT-kg523r_Ch7UGOr8DIyWzqxXdNyCdVZ7Z-afr0B-uKQyPdyziG9mejDVS27OS6gVmTCX4j"
    "q1jgcwmdJPDK04rksmrUub-pajm-TMjyo69HFasAocOdsy7DxVW1xUy6-rHW-s1wiM8QQVKhA1vu"
    "8EonvioOF_st2aJIGfuoMqAV_TZCUU6BMVLlpg9pPz49gE59kj37ctoWR2E0xOswBcf2EAHh_DZM"
    "jtVQ6WhLrxaKmyBm0UZYMsbMTqVM-los3pCGR2kUTbrQCx-meI4uhjaulgpl0U-zY6otdRnZDeSv"
    "gOikT5OK6bVww97Pgsv06p9_f-D1M5U6ouljrxqhC8xKvVdK62cOk-QzjI-8QpQApl1JTazOGXWO"
    "D0HXgI1YkQdttbNDymSLxjzAwt-smKPLmSwZZ70lL1tmrtggNF9hgbTAwaQQJjIzh53P7gEXP0Na"
    "ZPe6zdjwAAAAAAAAAAAAAAAAAAAAAAAAAAAABg4PFx4i";

// Header:  ``{"alg":"ML-DSA-65","typ":"JWT","kid":"nonexist"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa65NonExistKid =
    "eyJhbGciOiJNTC1EU0EtNjUiLCJ0eXAiOiJKV1QiLCJraWQiOiJub25leGlzdCJ9.eyJpc3MiOiJ"
    "odHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSJ9.V8uSsRrIPSgANK"
    "Y8D6U_cMcVNVchHD8mkAip7uEVFWm2FeMs-mFg1cDVfNXJ3iO5Eg0TUaw6QfXPNtrGOtF1wTtNHo"
    "6qv-XoSNmiLPi_0T-dkUKwvqB8dbjnwAjzKFvufx1qF-WqPKhnVqg27iXeA3CSGuvV3F4GsWi3sL"
    "dJAg77qjIV779SlOsslVSb4rAS-lVZSggJ76rbuNrkMlrOgnjBMydfxAI9hWHUIeuA6v12W4vru1"
    "MUGPgcOEuynbYAGtwF8Y677aEWEgtMp1v1g16fMWWosoQHVx1l7kBCWUeKWOrpMxKYszqLipUEWy"
    "OAZQmQtkH5apoLpC6TxmiMRAdvwcZ42ikjiayo-xkAJSMLdtzxagL4e36OXixAr6usMn3_FMM78S"
    "Jom2FvzbQfVxlDD8XAN3uMZr7jc7CHeczjCX8csaeeoTrvl1hrbE0bANRKhxs4IABxDNUWtcXF8B"
    "CDR45iK_DqdSufkPxHfk5_76D6wloq2vFZdH1sQtFAyYg9UWY-8ZYrIZ32WsSKk8M__TEllaExbW"
    "N5LNyoHsjkGfCy5xJBTmqbQIsp6zE4JR5fGJzN0Il9wYeZoxUPKs2sK0PxMjMwusjKr4S7U17Jyb"
    "JCQXPpqs8K0dayF-kLafbMA8_F-7ESLp5baHH3z45Pc8BoF9SnfkbEiTzS6GN6SYaiIehMzpyN6q"
    "Hw689mexpF47DRjOxys9En_39EzPJypRwNYCYl0uNgrlyBMm4lxXbOMEUrR9knCynbNA3u3Pc-JV"
    "H7NMWO4xzVxK7eC7DOF53Q0GUolqL5QzfKQudQ5iGx3lBQjnxtCoOnY6fyo9u8lNGbP1XZLYO5MX"
    "b3SRNcbTyvx3IKx4qUWfGT7X3TJZoB7jcQz49i0iSL13kMn7e6t-jIbrElqSLMfK8b1CvF2ZIPdu"
    "wCD9NZLRU8WE3s5MIJQvBvRxzOVZx6F1EpEk_aECQ38_JS3QaqSoM6NUExoRaW4pYQdtdg18o8br"
    "SnKqcKz0kFEBgEw1wbDucRTZCWaUgFI9h01EGz0MKDUip3m0iB72J9sLRzgk25lUAkIkfUo85I2c"
    "__yqzbDS01nOHl6SHXRUCacQ1DZNw7hIY40Wc0VIC4KVXDK3J4uaOZdXRPPRFiPY0A77i8-ABStF"
    "Nr2E1wVlsti6NgJGhu_pqVd8rf90I6RwiI7Qh0Wtp9toX5eni6sRUzlnjnGu5VAbj3NxMf_Fa1dl"
    "db_MrNoIVBuUmZTO5BHu0WT5uPqtEYdUPjLAwSHJiaN-6DFHTUT6eo4_dDuASde_Ep02ld1QG8tU"
    "saKGbPKrsRQA_BgPTuIy9olnhenp-n_i3cHBhTttuP033v01NWgYGDK6HpQDb25KZibeCkzzBzx1"
    "Ad0fjyzdwVRBfuYJAWGmYFg1pYOCwi0LtGhP6Uc1wP6-geqDnSs9QN5CHVY-lHVO7TqN9siptQW5"
    "tGKCgA-58sAsl7u_ONPtyMlZAicZiO-eYW4_O8CVkIqgLBnc7XkyS4NYI-s-_IZXMzjMz9AXj6Sc"
    "HWlykqSKCT93rO8Yb-9CKu4dsbRXDwISDjI8p91s6YaSv6zMVGPt2n5cFiRKyhQNGiMQioDH350p"
    "3FSqCE2sH2OuKTOGZ4QL9d7-xRsN3V9OxDx6ykMbBwS-uwXes1mRe-zhnnynJlowzf8XlHSsiS63"
    "fx-ZDyT7-cAP2svcndHhAlnJb81VeDUcZCleR9YpkhPuwYYZoOww21HSjxzYPSwIknv-iorKCivP"
    "K27nIoNfnoCy_SEO0y4FR6D7jxjYgN3Ca0EBCvqivoWvMf7S0Hnb6Sa1oqCKLeRtTQdjgfNHSHTs"
    "2llGeyg_qMw6WIgUK0P2fGqca0kxgs7s4T8rV1yQ8nqnWxKrRqzhKMpUzB2dMF6QAjJtwt-NpNaw"
    "QT2RR-pBX9PELBRTOIMHH7OvTeTruG8xCa87iilH4F9fcaofGji8EE3BCTU4OjgfGfJCTfsF2EAM"
    "y0rnNCKqpGzs0GhAQCtm7wWcfCskzggMdZhJeecHpparRXwiweVSNqNkUzktUoSyIDkWe8F7RzVd"
    "DwhEw6REnwanqsIVgWvV5PmpyZj-ohuYScyflINCwuF4Ig73vW4qlcCf7pgy9tlffCalOH7vCOqx"
    "opW75nFrpgNFEyEUxDK39LKFokNMiNkzpUzPjvUDAT9DLyYxCC2M3JDvS031ufqZKWXVfDewu9UD"
    "aCsd7A5aAJIMdryhrp3KokBNLxYz1yl96PjJ1_jVtIq_1fcOkg1aNURC5Rfo7wfv56aKnUZ2G0W3"
    "OEw57BKVTC4pYvQ4Q7Ju6U1bvs4oyTLCe0zsVlC9avTB8RQYHT3coOrELQaqd3Zi7ddWaKdpYa_m"
    "Eyb43c1d7G6cV9ksF1mkqKTngvE2LDxp9Fhe15mKlAvJJ8Z77Gu9SEwa2JcwYEZws1RYJNInCCX6"
    "kC3ZudTfqTDU0ucJ1jp7q4bBziHkdDvuAF1C49_ESQm8dQGg6zkjnNNPZ_AePHzFIiJ9GljxbVYM"
    "zXrmx9CGjcXuUu6ktS8DaBPcG_1YZjDlWXDHmDczFjr-jXBpInc--lUhUEpljYm49Ozg2PPfaeTi"
    "JEJqcIuxgoi9Rvviahga1BedSsn5y7hfNAH67JPaBmYbZ8cmtDHxErYxXY68uB0IEf1whnvicSf3"
    "OOu__EykRtiItH55TZ2liiBsRhXC-tvklh2Bt4IymyY6PfoTTB1qCe7sXjvnSLbjslDXmWz7-IJ-"
    "kW6-wHbwQD0hAMuN390sUbt30RcW_BOb8gksmqZy-YbxwXWFtZ5SCGLCDqcB4klxhPHozsWPuM7_"
    "_xj1_0ABl7icjRPyntJEqraaeZBQ0Dt9dJWeYYvDHeMm3eUe52-n3mEr7eD2DvT7H17S-UBgNmtR"
    "sd7b55CzM96fophndn-ae7cn4TuxLLyLr5lmNrPdmWLLKK-sCX177B-Bn1cfOLt8-uBlIbJcceP0"
    "ZjwiHm_XMyK07-LDWk8mOM_mGveHTELEwX3QwcGmtqb9iAde0y5BzSyfpxpLb1r4rBpjqRXTPKuY"
    "CkPyyH-t1XWLBt_NhF45kwcLSMT9qW-1Fy-1qakieoDslLf9lPAmydY3SrCINZFwE-dJlt7GqjSk"
    "Uu7cNF8VcH96LUbfgwTIzGi9zO_r2U3DLL-qUb3SZxzAFiKgQWktSgvnF0I7zLz0saM7iAqT4Frw"
    "lrESBldC6GWQOYG-M0zsJRV_fJ6IRZ1SeuyQYF1sze9lULprNCf-TmWecLIA3W4w1O2BHJSJIj4I"
    "zAy3jBZwItdO5bW4hd_PH6B2QhkQLoCDnrY7vyRVA-k9fN-Ao7libI7v36fDS8S17wITSd0P1Uw0"
    "Y-QnQrAooPgHFNywQSyGQddDs4GvXrFTAE01jSx-5wF3KpgbQ_X4aATwrAHQU4TDtFLa0vQoFPuD"
    "JQrhqqVKu2GubsAfO4X8MZ_YyTs6zgJ4GscjV0bYSEYa5gdgprPBDZivjI_xoSk8_k1uaPFp7LDd"
    "DIMVHJ4_dRWK823VXIRdW-VpBJsZxGpEcJqekBOIL7HwGoqHYjtb22RqA7FWcFV8AEt33qkvnOIN"
    "vXmjnFiIXSKqBqWStRmdvZERPtnYLIUIYUerWxqmrFRRbpYAZXPIzlHc6EA7bP28jZB7Y2-4GS_p"
    "5HGbRkp7KJBWzqQlNwBR_sRo7Cp_u22r6lUr1Z-D50x6VutitHf4bS5DCcoWLSGcQKr9FZtPzpM9"
    "nnj6nXQTMwzQPadjJUpsD4ZejGwUSVxjFCtlDpbcl9HKNYZALMOx6yWSdVcBmPlYSVx5EqcjbRaS"
    "cQYeXoN19gBJZTuX2QeepML0I2l-pKKcJjYwrS4Emy5foM1tKCMFCIJqiW0sTslIPhror_LVMpb1"
    "YGqI7qsw8ZYZjD7E6buktbpaDYnc7tu0o90n-Qq9Bn9KVCjJWYYUj7ai5ddt0RZcpY9hwD1T-gK4"
    "q7p2_p7Yo9l1x-TG0Lba5lg7meRRwmzPGYSej78bFILE_pugPTtybPlvPC-PZEsVQIV744Htt7cQ"
    "ujzWA6jsqSAhDpiJkTA8aTEyn6X1TCgSwkUgQRqBPQcBAL1tfs00_1cRR6Vh0NOrHAViQduu-RN0"
    "UPr8npa2Y30p3jr5Rx_WolQY90dYd0ks8RKSny8g5Rl2fuX16c3X-xGdDfjeeZrtpJx9uT9M-Uj2"
    "YQkYvkFbX5iBqSm4iBnY2mJNf45AbzrhYsiYmTA62gTgg7tI0c5_mjb-DhX7-JGkBWjzN-smDPUJ"
    "wS4jZyesqYKfnATZvMhjaVXThHKcgKCqIMxDNukjArL1oXUn3b1tm5ywWmznVub3CHxeILFi06nK"
    "yytcMZh7e8AHeKlDhaW2-uvsjn9BY1Q4CH-gAAAAAAAAAAAAAAAAAAAAAABg8TFyAm";

// Header:  ``{"alg":"ML-DSA-65","typ":"JWT","kid":"mldsa65"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa65WrongKey =
    "eyJhbGciOiJNTC1EU0EtNjUiLCJ0eXAiOiJKV1QiLCJraWQiOiJtbGRzYTY1In0.eyJpc3MiOiJo"
    "dHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSJ9.bYvyMwF9QmbDiNk"
    "rG_eYJMZSSXIyNNn-w65tZTb5yCELbzBEU3D0NW0WsQNklOfkqNc1LQ6SvNZHNk31WIyBQVramhD"
    "NZLY667EbtGVbSNE05DxEikQ5X7RSj3Gri_n3nr8kFATWmZeGCZn9sLVW-0P8r9gfDQZCuyHSgDy"
    "fZHWV8za5KJByuS0GmXO2o816YnNr0fPOYNRK0d_KY5L5HzeCci3fVBCP8X-qexyZPsihQQM7Uzq"
    "KC96k-JRRdTEJA11f3EurZXw851-3DsqDTObjF2CPbitF7repPT9GSeiHjC7Ljf7vOHD8aAtkdFv"
    "bIfZjXDUsUzt7i5Qx2OLhbkqKHjl9qwfmJk_gKGo5f_cQR01jdFXmPuu3ybg1jW5ydtyUFWBOOVA"
    "KrVz0JkHY-j1soDY46ERNXOdkZ66wbfVQbNaelfgZzGg6ndj1yh8tn0rrJXl5Orj4PR3m3TIPkX6"
    "7JtTGuNdDS7i5D2_YahlAYDF2N6pFwZUCM7Lt7ahyJOlEK9kwo7-DG39sqKxkhcQ6WgRFVqTRkgy"
    "bnITuvyYnFMBENoU-WozXDPFgkZfjjIw5rszctepQNL2ua1TbYhqU8u1Pvcdhm_pdVDh1vsG5LyG"
    "6r9-QnWzffs9ubCatMlodyh8dkGBSbQGlq8S1aVjkrSDbZY1CcD7Vb8-GBPiH7rrLE4OGBj47qh7"
    "tnMpgzCdOsChv47LKu2VjuWWj0TcV778-ISZ9uCJTpTGyWb7vqGvdAvmrVGWJNRH7d-qnzMyq3i4"
    "aGoagJA9kF7jfOS-eL3rrxt-bPV7QeOWJ1l0dlbPhWCvx4ofzGtgr5uBK8lr_WEYyydwzayQzWJ8"
    "UsWwumetNY5ZrtY1IibBUYuCdq6zTpaJUvTKdjW9HrbB4X1mkCa6jXLlgkrOnJKZ-PaRem0iTx3Q"
    "FvjxitkEtFV1P-KoNJaxOyD5viAormldrwA_zMshex6d2f9wJSsqoXWI-9g5KA_16l0Rg5nibafJ"
    "T4QS9EzpH76p1YDrPKiiDpM754lCPqN1ANiGjlg-k0DwvtgJoX0Fjee1dxxUsSoKLFboAsIQQ90w"
    "wG9jZS_1_xM60oba4NK6J_9uXZHkX4UqxPvG27sn-2i715nMBlxm4lMLJaZuemNag61icB0OkK4Q"
    "8TjtOtYiOQ_5_eOebjxej0Cs4ZzqxYX8BxEce3mzWXr9JDEee5s2QjrScTq8TlkpMqyqfgtaeISX"
    "PwSxKpvr5ru3aU0FLwU1GsPTFt3z3yUoeXOvuqhf3y-hZeKfccSe9a1vrI3LjLHjMJbouJzbcZU2"
    "u_sLHHorvhJD7qsmky7DaIKE6uREvcxxK7aymp69bagD3WqRGgcUj9FAfD550cBCbCu5Wy6dZ1qM"
    "KNxuh4hqEhHfHCoJGhC_MZRmW_2NrjVtHKBE_CMLQwiYFQSC5a-ibsOF3btCbYkMWg64DeUjlKDe"
    "dSpmJYG3tDRyXxvQ1Gn7np2OGimHzZXh1lqQSc8_uF36v3E6I6qpHoLtD6vKIs7C32r4jLeXoI1j"
    "DaPIwqSu3hfJyaPNG5g9PEuPv-6UXGxZKkNYGKYBziMjr0WrhIBR5kTVvsiqgxyR79D0irBhtVEH"
    "ZauGMLL-C64l8DBzNOzxvj-EmUq_GNX13bUHOM--x_J0nc_NuVGMctURhNtZ4OyZCdhn55KgZKYH"
    "Qv8FvsTdswt0ak4Mc-Lxj9Oj-cFGnTfLA9zHhfz7Yo0dWqmVZzLlN7Jj8NC93OimwYWajxURgWpH"
    "NqZmYrYcXChkiWhYLanZ1duXIfZw9PDv9vY2YYnuTxVwTAQZXAueKcJvHLn-6OY7rxXUf_Drx9wa"
    "4FXoA7gpLIC0hMoJGzYjah_-zS2pcPRX7xuLNF9cEn-cuR_jdYqpq7dUtrfFpwuzQloU1fkgfHf_"
    "7Rc3x6TNyNAiC2agmUo6XepjAyvKKur02f_9he907S2WSMwv7GHGBIUp9kXj8butjQ-dRi8HYMET"
    "UGc4rLZNx9reW9LQAeM-5XHLvptIDOOZAKTxtWE1wYCFoKc5qjZDbxJ0p4SDSAiPSTXrAcsCqKU3"
    "WCoTIpSIJDHAC6zrH69ycJQ9wYWPv6NXcICFeoAQ1VFTca0ZB-h6N4PG3YFP3TYI411IDpcCHH5B"
    "nDsxHEcde-3CyVkNztoyPKhpIOIuA7_ZO_PKWBH8RAwFlxJ3r6u0BOYE7YpIf2GmOsVk33jEGVNd"
    "WIg8eVtc5la6pOAJCKibrzPK_WTzRDCD7K36tfx_LkqRhm1VeUAUi_gzhxtC4Ps_lPhR9VilNn6I"
    "VBoDwjfBfBGaC-SZZ6qJLTC7ZkPjoqrpjTRJ4Gokr4ROlmH0EJfzn0fLsfJ_GcaU1FqCLG9PK30R"
    "zlDkSutQP8DVGdRsB50HXYjutpkcIWcaIZbw-fbUZDr8ZQ3O2d9FepTVSz-wFg_O_p_st-JvIPeV"
    "9fMqUWfYTZ9pfeEHFtQZ7yzEBuWX2_OMnDNiXC0XLu7Y3SGrO7qplP8lvnkdC1Qmlyam-lAoRyhv"
    "gbwO3Bh_NXnC7xYV3mf0uPBO81crFWVpCjqJwEyiqoNWdJrZK6PxBiwgqGNqQ_Gk8JaVW1-8uf-N"
    "eDYrkMHhzEabaKzQWQcU0gGYCPe-SYBbNs8LD3LChIIpfGGUuuT8lWa3s_Cjp8lNbSRP05qLo1P3"
    "Rf4EtO4uvar7QKoMYNhrnwr8xyzlr-cEFN-BIRJf75a4t7WSlSrSOGQO8JuHZ3VEivwSKHn-WgNl"
    "Ntwyi18vpr6I6C0Yiml2wnp91FTGZcJBBd9U8-0txvSzPgg4CmQXEQa5rzbtV9ZepLJP2LoeA9qu"
    "3gqJ7J7W_qR7P8tX-SXw6KNM0t8vU9ZXxowkl5z2LJ-7aW6FgPUuKUZCG3YOs_tP8-RNTZZVjUyA"
    "im4YzWzDL_uuyej4gbko00O_dlb8UYQUj6I6yh4SKDdcy-AnOkjUnpqV-9S6CjN8HZlu3RI6IWVe"
    "g5_TL5Nq63ZgsJGQKEDU5lbK5DqgyKr4bjgUJ6unjKFwDFKLIkracb3BXr8DGgu0YwRuCwrsTpZB"
    "82sA2Chm2FEXl4PIBIqjCuzzt1sQvMn9tHGjk-f3JdRcAeuSc3Vj0jpV6hmluZ3uX7I81I3CpKT1"
    "JEkxbb1mM1pkCPVVN8ccnSknhAsQJ7MtVsrEh_hQgsaHg9EVWhDiKx75iR3Qr63Zf-ywWc3XLSoP"
    "m7nyxO-H26OMB-NirYXpRdkht78seWIy1BB5z1gxea68g1TzzYcSks0UIqaTD87dp7PKRR6zSdpV"
    "7DThF1gHijhZlOYupINaPhUJgShH4gz08RUaaTwEOwLPxZs0bT3uyp7cU1zWKbgqXWArPsKoGAQF"
    "ZFRC5JCijGU2Mwzx8oMxuPncNl2Vps1pU6p2CH2SaRXOhpZCdnHiuEG_HlBzFBOco0GQSmmUF-eX"
    "n3V95AytKWVrPgeZj1-VQZI2Rx8HCy7sM0su8dtJfnvHJuquplLSsiIqXNQPVlxiMU80IeQXtHx-"
    "O8jXtAGat3-gSV2Fz_H7FXSOURI-YHz1HOeJwScoHWp8gAtGgI5Iipvo3-gMUxA87PxGvcwZpW-h"
    "W8cHZ7qUatJHw8rIfVsLmT0glN7wwYALgpeg73ZotWo4IOFONGsVLi_2AWiOw7W9hwVUY5sjDrXP"
    "K_qUdDBuNjr66qAaG6cGF8BHOaW0iQZvPuuedIKJwGZ1dUebycOibXGKvG87dNKTgxTSGUpJPh0O"
    "qI_bMma17HUkuvqeBOWhl4xlf5siIzeltHJqLjzctvz60TTTa1cmXYgvd8uMyFH1V6lt4lu2saHH"
    "v4YNqIuR2h-taHNUa7CpHciURBp5IasGZMkRtasxhCb4LxXy9cWo8Ftn9ZsxApQUM8X_jvKHNiPa"
    "yWxKQrDlPIItQI7VQLSfO2JAXKid8uw-l9rKrEOGohJ9OyMhXtM1i7tqC6jdiiPrKbI9cljtaDtQ"
    "kUIg82D4fE8imGusSRT4DuuR6BzAfwozXVytTVuhLVkFdTyDMF5y-YWFJdc0O7olP-yl2pb2sgNJ"
    "q-TS9JLwnRLqPoRHCR3UjznqmtSXuKCs7p9wZCL7kL2jNBDxA3rUeZ3YhzmpdI2d5ar7MsRfcBLQ"
    "DppEer9bY1IfYwCuSVE8Nvcg51G9OwjbVVsIUd3HIfMR7OhZSdTIjp2-2FEdJx4gMkZweLqV_w1f"
    "Gc0lxrwHbcoj0_R7jOfJoLle2ia4BrPRq7ZALP78gM3UkM6GyQPBcrVNehuCvP3gGyIcRqRtNx4s"
    "RuY-lQMFeIfDXC5A37dZPhQ0KXdIGRcGnYQigQavrtzeQ5MJW8ZJYHUcIv6AOECaLnMXeCyRthLn"
    "f6AzkOD1qg50WRY6eq7HZAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABw4QFRgc";

// Header:  ``{"alg":"ML-DSA-65","typ":"JWT","kid":"b3319a147514df7ee5e4bcdee51350cc890cc89e"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa65RsaKid =
    "eyJhbGciOiJNTC1EU0EtNjUiLCJ0eXAiOiJKV1QiLCJraWQiOiJiMzMxOWExNDc1MTRkZjdlZTVl"
    "NGJjZGVlNTEzNTBjYzg5MGNjODllIn0.eyJpc3MiOiJodHRwczovL2V4YW1wbGUuY29tIiwic3Vi"
    "IjoidGVzdEBleGFtcGxlLmNvbSJ9.e0YRjq5M4sxDpBmg0RbaX5TjP4AQx9hEaGaznVKyOiu5ngK"
    "xyTYjWBjvoTadis5mwq-Cpz4GWcSJg4S5sHcfJ3Ze0KWB8XR7v2Z6aStY2gU5SoIBAQ_hy96Vm7c"
    "A9aEg0xQnU6elDYEl6xGRBNc5GHYUK8HuMWeCz6-YjHNiqy8WJMPyrf2xHcS-w1KJyVssgCO4lLS"
    "M-GCAmcV_3oK1Rd24ADxRJhOOj64EqHFgU1veVYLVYE_zVPP1E8cKMZyGWKtqCwIqegWwDvxDlRA"
    "6TtlfY-86HszWX4GPhIlh256tBYT-7-sQ5SVVDF5V6jqAePEEJEeSxCbKyCOljTU38dt2sahTbzD"
    "a85W2KL1deMmz0cRUA031ogF_StkHtzs90GOcOFGClaxFxWklLxLSMiI41a0yxLvnhVkj3pd3xmd"
    "KdauVL2Dr_TkDixwAcJh4xPOsPSdlkCZqnmEJcLWX-z55SxQqCyDqzwMwEX_KGkRtVEn91nxK2hQ"
    "k2tMQUb4YX6wWxlaotJMHzKHhBDgU7WXdXJMeEwIony4M_e2rIUQosLdusdTv7Y5vqExjC7mxLF4"
    "gpTw87rZWbaC3_6PXtPNPF9Byp3E7hM4qgHUXN9BBAG0YNKMvcnocu4ZEm733rcZwgSfpRKCpjSW"
    "PD-xf2cC0g71JkfaYvQYoPeSRNQi9R2mT8CoyXJ9I8kRGfs_MswzlpLHZCerKtROMlVVFsVwfvMa"
    "2pQQDUw4FXnE10xKok1sM8KOfx41ixTpScfI0NNLUjb_qVYPhrYDIW8v2mMH3jowyuucEaVxi1Di"
    "qBjvi9mLru_kbAAbtuHbKpnjCE1KVC-7gABiTXLjnglrOYYSaEOhamkT7gQ_kPQ0ZbjxTWeevD1J"
    "t-74cvZZnPfc4ml7Idf3YPqF_rhRj-aRcuzqC5-8VRs68h8FT_eLFG8eIaUZ--xORO6rl88vktDv"
    "oT7aoM9J_1u44C4MdDQg_FBYokYtP1hcjG-dQM09LpkVYPDcAvv9rrSgGwMTMTDvhrCADxjPSfWP"
    "th3UlmD7rNbD6UwLf-44VY16IdlGn0bV1sL7BfpD0gZNh9SZvJZ_Wyp17vi4HkkYwjrAhilw0IlB"
    "NAj1lXabEKFR6WrgAzXRZctWGNuVkzBFeHhoiX0R4ctbTimii0PCi1XzZ5rGA1zCpSQ8dAqWA5oL"
    "4RtO3CXy_iRWoHzLLhY_OuugaRqAgoJHuCMBW6VezQxJbX8W7KnN6BlZmzWMB1sD3eNbiJw4tksA"
    "m2c8RnpvsqySGtbqIIrEqZgkBkrpd4wZ6yhd9nZbAjHwz7MTpT_SeHfFgZvxTkz8EX2Z9yF_6HXO"
    "F7Kx0sDUoX1lNhqGeMu35aDvZwS84gc189gvryK04p8XlIrbqp_3MDjFjRoy1HjvW9i6mHKSZte_"
    "dgxcnxxY3eP8i87Fp5v8K3FpwnaEOBd_L_wiBDt-YqoB8uMpWORgYEncQ40u5-vnuMVjJVRrFk-z"
    "RhzhVe1Vj6JZjV8pX0VxsC6gCWYgg0AkqlIF-jCQzkawmy67wksceNwf7FmuSBsIVdcB4IXY-Kxj"
    "g0uKGm9PoYcDItHUeTTuCYgaHGMQD_ORrAB4SSbGX1H8PqQhWYpJHKZij-_DJEN1GsMiUSMtW8jB"
    "6BMrrrtD0j8XOLKaRhhRvqgp6_yt4NMRqFEFUdXlh_q9-HZWuvIGq0cGhj1FFB1mozk56BYebH9V"
    "yLqKDEKi6xEC8giB2hW5ER7f5O5kZkgc4D0ehVfVv16WG7sqkZ53oDwIHHJi0heYNmWKUavzWwzs"
    "Y-8ZT-ce4lSjOci3LtMz2UtMc8KstCpJVmEX-jjncdo9DLWIMxVy5smm7txfL0pICX5XOXjJ4dA9"
    "Nqunuh4cVL8Zor9c84bhgBRiIZcnk-ZNNT8bPG9Wc2KAMr17CSLGEbuoevux6wGlRAQJwRW1a00U"
    "AuyoWx4iUkxcTTyknIbiFF_JpZmq7Ln7isnrkMdq7F2DuZBLbmsicr8Ptl-ksaCpG35qhecKeUqn"
    "U-N4_q5_-7Ud36U82oFkN48yhjDtNkw3kA_BKjNFNAYGFKDjV6IeG7yYFRBarPSH75RTz_LDwxCd"
    "QbINCnYQuFN7iouLUQ8HJdngC-gsMrYUcp1pLKfCqHs09jgFXRUAuwa2Ldh2ZXLttHds6D8vBWiw"
    "KWH8Y0tnGs5p8j8Q579Y4icb2v8NROzNSB6UCcdW0l64cp6L20ueetWR-0_J8KsnHw8PAx6pQJ4k"
    "1hv8Lp0jhyDE2RzpzfVSivLGj1kt3uXhZ0EByjHIgipZXPS39_MJIxYslFi4yErBXVXUBWD-Gt6W"
    "XdXcUBHkLF4pNYOmcqx2TZvl69nyliCwu8rp3wJtldPul9aJi9AXZ98P4ErUB5Vtqo2QDR2F_PM_"
    "fhN4wddVMpTqmP6_Hj7tqDiypVMx2s-j5EDNaDrq6P1I1G77iDMZ0sarG5O9t3E5u9f7YVubqAqc"
    "WeIcThJGjkKZ_Zenv9-t4VRMgBwqtx_CfTlAfQzjLRvDon95cKWSyalrJhEWOhvgG6jzeOvGPsWL"
    "KgjGucSKeani7MI6u1tmseG7IHmluAkQujTyAefQ3lFSHQsQVWTr-t5CbC20c0HkdNE8HieVT9Xl"
    "QQX-jpJ6xfFUMUTMf6bEhFOXV34RFOJjNKa2U6y7nnQ18YI8SqigpieElf9rdIS5Vavpq3rq3q1h"
    "5n4yAEmrtCENva4m14o6q40qFeqE3onIt_NEJcHcdcAtA6EkVLKKR84jiGHzpwx4YUdn26WkjMN7"
    "dFNp0Qfc4vfTke51kUrYA9-vazEFUvboHKV5VIsm2rU-sASe1U540TkRJt0zK19XgKBGLFc2lQPQ"
    "RYbJO9zUjoCqtQsoI558_-MkaXO_xJPiemAwvlPhBXDHQrjuL0q1IkI9r37x5Hu678kdk9h7UEfn"
    "W0SQyAE7PQAQQoU8SLOCZZE5a57CHrd5fmJXgZThJmTU5fvfes41MgNQkYyQw62Q9kPiYnuekkHf"
    "6fxazkS153l3N4KaBDqkps7luXmpoaqIim9XP0rjBwfhVidUOKE-RmYfsCTe02ZcKYkvFW0gW3gl"
    "jEb21mH4vblXmYFWxuniRi0D5Wm3sYbhItjuSHeJ4JHDOP1mHRRqGMQNe-agdJNagk5tiNikYUkp"
    "Y9pWeYnC94hv1YaO7LOGTW4APpB0caJz4DG_ePjSAcJkqE9YbN8L16K87e0NNodozdANYIpw7SL5"
    "0EqBaKfjrjuOiCUZjqxm_vAnGX6_W1NncRtmrJLOq9x8n1pNJtlAMzeDRr_Q4FNZy_JAA-2RzQth"
    "-EUjAjIhULuH1tfmxdumqW5QoqYFqMOHfJRSgBexILM6OMo1X5hhAIcAXEUadnvaHInI5eHrlTH5"
    "tZJjdfRSA6vnKb1rQ9pRGX1uRqeQOfOBbtQnngJBuhLei3Yo9XIsNtCnDYhbH3wgRT6q7DRHdJzT"
    "paAwpPAYUtUHFLDBZOS2i3oh7r5XcZ6wZa_t8ZNdG9IhsUipRv-M3Nc3zdquONF8DliCT13QmdOz"
    "VHjo7ZfvRstsPE8DTW27DxcpW_3S4OmrVooHrXd6ApRA6MsYppu50uC5GIDigNsYpCQWrxSDUwWC"
    "uzVM1IfZLE-O0eVociwSBjo7eZSb9t7onuolpNeir1HpT1JjO4cGUBKlC1Krpja4eMekx0rmZoWV"
    "HpnkGF4WOp4zuc0LzOfekfh2ueO-tkR8yLnNQwOYbgZtqP-BR13Uo_PZtjeDkHQfbvHkw-9OLcJH"
    "uGIpuxhDCGHn5zq07EkBzAO06E3Yt4-SBJH7a8jvC78dSepxvhD3XBJknl7xtDup9hPS5YlggP_t"
    "9K5GsdrueZmXg27v-o0YrwzdPgm2udbpH34JIIoqZ2GsFwnqxi1nYt77r5GdJnkWkxlBZ68cr9Zl"
    "rP8tbCXeAgJbiYAtzJQQ3hSTVYQzfbeLZZn8trzxqTU9D6yJ-cJb40rVUcSGNaMRvWyJ4ZkHS-qV"
    "hrqZlGvRJ0VYF5JiiqNAT-OmYoXqx9-f-uV7TD0_JgaaMdfWQNZ0tdhXVMOrb7clZw-cop_YmXTL"
    "Ma3uB8_ui5ayn9cp781uojZF9wXe6rcsoI_8E8lmua216Vh3EinoDu1GWJ5IITPZgegqMXW5lexH"
    "nAQGyIkjudMRb2DHDr5vKE5Hz29XnSZc_DvftsT_1ILR2EQYI3oquwCDXJP2CXrWR6bVF60Kslou"
    "wHIJCej0R3C-JPYSbBo70FnQA5SBNwnwRlth5KvBGHcXo1UVFOaLSDHyKPRuMNB4yGVF8ekS8APJ"
    "0NP4Um_Avfb4AfKbyxLivxAU7wUgTHyNBpv1KjK3i9PVJXKu4U2FkqLQYj5rkAAAAAAAAAAAAAAA"
    "AAAAAAAAAAAAAAAAAAAAAAAAAAQYMEBUZ";

// Header:  ``{"alg":"ML-DSA-65","typ":"JWT","kid":"mldsa44"}``
// Payload: ``{"iss":"https://example.com","sub":"test@example.com"}``
const std::string JwtMlDsa44KeyClaims65 =
    "eyJhbGciOiJNTC1EU0EtNjUiLCJ0eXAiOiJKV1QiLCJraWQiOiJtbGRzYTQ0In0.eyJpc3MiOiJo"
    "dHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSJ9.FAEtdKm7vepE2Vv"
    "pyBhL14kcIL6KPpAtcxQUOQIW0ehdUcpZyujsRLrTmg2B2AGaQcBEKzeJsR6KwaJN9CYEpdGkZ8d"
    "RXVAZcmWFKdAUYNK2pPkCoHU4LNfmnNLuhSmVpQo7H5hC9-ZjZ8dBR-dylFDnTV79vmQBeoQd6uG"
    "Y-d54yDxF6DiwcsweajYomCpX4dJEOIUMvT9LO2n3MuM5ZiyiVunS0GeYWUTVK8ULrUKa_hMy3Wu"
    "j_zKCaNx5e7Jvt_c-1C3pMonUDP9KFENsuAqXUMgGrvZZAr-fuRTpLrQQIASf6jeyRCyqgzmQW_O"
    "4H4YKvFVW9z2grUVFhUYY1SqPrZ0dzLmwd-z-i4QITKqOjrcrRyMw5tGR_8X4h3-EfxZE15tFsOZ"
    "05rfPswuWnmwReL_Ysbre1P4ZEvSTHQrWJ7ZW77PHojqwo1PY-APzT55jkyoNA5jJQo-g5t3v7Br"
    "VyBBiBB7EGbKOoo-ZsuywcS0i-AVG5d_JiKzSrl_9pI85PMlbNz20S0-wx3WbyuFGCROnus4rtXi"
    "CY2yxtR55Uw4PfxgQ3gXHeJr9suVH-gWhT2tP8uKGLWAEV7WIjjas38jlgqOLOh4h60pI2Cg2qo_"
    "CQkpjx4SUH7PepQhE3Bk7_whiSUbx2viPIKK5nCmeQaBXSgLQ68GK4PduyirZ1eCGrbpxMiXCHaj"
    "tfPCeEpGDI1YT5vJHKdtMJhZR2gwLW3FDOITPSVQ8GVjOGUrpuQm9saMaQolMMe4gceZEgtKb69c"
    "0v93p8lyUcSFW1x8w10_lOhIqYOnjauA7iUQFjnqc2IGc1kEpWwdU1OzQ2cK8vooNFsEaMso1ulI"
    "Q8s_vEa8ETZxtlL6lD9kHOncKUlsbZOD6xbkBRlvZj0GK47Ov077yXbVXsgymTRaFMFRtVBzIehH"
    "Bj5McU0rSpWgwWFO8YS_ldJAXQxHmxhEsI10618KsKjF6WNxhPH3oYwUxzEa9mMxPrrucTQwnaiV"
    "MJfamuyhycmfauCd2XVEhToLJqtnTdysA2T0MkId3_ua83q799BbDSn40aY53Q-jGoHu-YZLH01z"
    "mQF6cA5ht598aEyLGFhAZrkUFhaib5tUOf63te_74yguNsuVYTX90QC_UkdPA3tlIM5S4CzUS_mR"
    "uSKqYWfO3ka2Z0mYryrzftqdDlP5NK1Dc7B9Im9Jk6R620wf28rqBBI6NGiYVw-7O-E5m6K5WkXd"
    "0NeXe_3n2m6ty8pI_S9rCWg4T-DiM3M1MhofICuXbsqD0HahLnueCUi3g1G0tkxWcZtSeF8eGDat"
    "3earOIspXgt8xftIomAbutBTxQu76YregvjAbRJNCNrV5_S-o0N3dIVAHOh7-DdEwbOMfP7mpx1y"
    "DkAvMPYDsMbL4wIJ51GBx10moph0QPVIE-9-t6gnM2tC5wMzzZ2rRX_-mNMK_cYwLrD6IyiLeosn"
    "_pn6NqNIz1ItgA24WYgFKpWtZNGSn4nqp8YvFIZ_KhaBNpjBFc529hsqv7TwqkYqNm9kP2kGWe0I"
    "2-4wLyhSDT0Y51o5wDw7znQWU-G0ZMDHk7vJ7EnYMDakJZe6Vf-0l-nSZ_ZdTOd6jNcsbtOIW-Aj"
    "wDztIEjmBAii8c7J1E5BQTqI8dajh_jLG2shbLpjn7-9kif0LiLuuEB-mmT4bIVGv5VoGq3J_X_n"
    "FGZSnkE6D7nqFc9nVUe76dQavfoJSInLK7Le97XbeM850ZM8AL2xmT6qst7oUkl26Oz3SDz1p-0z"
    "0GS6CTMRaWBI_4U7IbKOfyRCXq_x5YeRCTszQSrKi_tDjszqAWJ85HtXF_IinfVT1K7NGvcHoG5l"
    "KDPU8nZAOCT_-ioS5GZxmh-12XGqZ7cY5VZ8rZTybrKfJHNtovkNGeY95CwLr381e-zTGqkV3EOA"
    "DGTVQbJMbOy8wgtTlh0CKARGoP0ytJcHrxTC58ZAjYC_YwQgrTvVIL4wAveE1ZT4Ok59pCbiuhpr"
    "O3Ef5gtWPWop6zXn8uMxm7z0IjOwCvW2KTeB3lXajbzf8bcnQLwtScw-B2xcxEDxj5esBlwsFhcE"
    "NU2BzHDEPv1AEf02YRkpHQtFUVI4Q68bz5lz6F6g647sxQMM3IX6PbUIztBYMplH6yv7m4gGYfEP"
    "CLclHCAt5Ti8xlINzCMIEZRLsj1APaLQz9rr_CdChloG3SQ6-oA4UQGQBqTNPbHzctTfox0NNl7Q"
    "oTbojVzooqaR9ufla98Cdopc3TsHO2J6OxlEwQCfHu3VEYy5qdsa-gw2xj_gUeXE8-grtsmYSDyy"
    "QBVWG-f9igupk0SM7EaKIS67n4URyRqXohvAaUzuC4u6KaONa92cyE9yTzwmiKelRqWngRyAIyFC"
    "QJNSzFTQUG7gyyOrW4LJVToahV_q1x_pwkf1OFk2qbxeya85hjJOh7j3PbQzrfLjalEuQ8NMq8-M"
    "CzqAF58pqGLu7qbq9DFpnXf-iW2c8yaVIYIdYfDSISqBLyP_2Gbn8dgOHF12g4j4kvJBBxBkl5sE"
    "7gm9H2zhcJOZ2P-UQv_2LRlYZt052GRfh2-LYwfxjjYxiiwtLEB7o0_Yh_24mxUgrYyHG1EdV5l2"
    "EC-JVmGtsD1oKx3s6oKzXhvJUPUOHdF9X_AVhgtxt6jINFac0BcIyreLR1yZw9CSgrNYP6oCgvHn"
    "pHhdmuuZsXodNKuBGhJnY5u6EM0YRtudBxfyhMHZv26gFn-NrllFjocWX4GbV_83Wg1RUf8P-CJ0"
    "GnSmuylOXuklWRWzT7Im2otEZE5WBkNIkncosoCZX0E3oskZ2o0rqsUOwyABnxH665lO928CWBm2"
    "PeRwvYO85jdkt91BuMRoP5oDVvVgNtF7jdGl7zzebzakmMsNOs_hOnyRL7-vILFmVNELPeWzHsvd"
    "k1lqLShacsqdcpyUXmnc93z_J3iIu9cmv1Wtt-GvwaK5zw-YqWXtBxbKklx7giN0GJG8nQABDHjM"
    "6AhutpaELuBalL4WgeDxmC_YnQUCziSuDietXizQ2Py193C6cQd9MDlJUzZp0esazxbzyv2hQWW_"
    "FCgKiNT0wK-QHg_PFul-tVlHoy1igvCeYuqEI5CQ26et7P5yklnb8w5q9f0gSIS4vMEdIUlthbI-"
    "UlaSnqaq7w8_l5uvs7gQPERcfIyctMj1Dhtzg_wMXJCc7SFJZdK7Fy-bx9fj5EBgaODo9QkpXWHd"
    "8rb7d5gAAAAAAABopOko";

// SPELLCHECKER(on)

// An RSA key and RS256 token, copied from verify_jwk_rsa_test.cc.
const std::string RsaKeyJwk = R"(
    {
      "kty": "RSA",
      "alg": "RS256",
      "use": "sig",
      "kid": "b3319a147514df7ee5e4bcdee51350cc890cc89e",
      "n": "qDi7Tx4DhNvPQsl1ofxxc2ePQFcs-L0mXYo6TGS64CY_2WmOtvYlcLNZjhuddZVV2X88m0MfwaSA16wE-RiKM9hqo5EY8BPXj57CMiYAyiHuQPp1yayjMgoE1P2jvp4eqF-BTillGJt5W5RuXti9uqfMtCQdagB8EC3MNRuU_KdeLgBy3lS3oo4LOYd-74kRBVZbk2wnmmb7IhP9OoLc1-7-9qU1uhpDxmE6JwBau0mDSwMnYDS4G_ML17dC-ZDtLd1i24STUw39KH0pcSdfFbL2NtEZdNeam1DDdk0iUtJSPZliUHJBI_pj8M-2Mn_oA8jBuI8YKwBqYkZCN1I95Q",
      "e": "AQAB"
    })";

// SPELLCHECKER(off)
// Header:
// {"alg":"RS256","typ":"JWT","kid":"b3319a147514df7ee5e4bcdee51350cc890cc89e"}
// Payload:
// {"iss":"https://example.com","sub":"test@example.com","exp":1501281058}
// SPELLCHECKER(on)
const std::string JwtRs256 =
    "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCIsImtpZCI6ImIzMzE5YTE0NzUxNGRmN2VlNWU0"
    "YmNkZWU1MTM1MGNjODkwY2M4OWUifQ."
    "eyJpc3MiOiJodHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoidGVzdEBleGFtcGxlLmNvbSIs"
    "ImV4cCI6MTUwMTI4MTA1OH0.QYWtQR2JNhLBJXtpJfFisF0WSyzLbD-9dynqwZt_"
    "KlQZAIoZpr65BRNEyRzpt0jYrk7RA7hUR2cS9kB3AIKuWA8kVZubrVhSv_fiX6phjf_"
    "bZYj92kDtMiPJf7RCuGyMgKXwwf4b1Sr67zamcTmQXf26DT415rnrUHVqTlOIW50TjNa1bbO"
    "fNyKZC3LFnKGEzkfaIeXYdGiSERVOTtOFF5cUtZA2OVyeAT3mE1NuBWxz0v7xJ4zdIwHwxFU"
    "wd_5tB57j_"
    "zCEC9NwnwTiZ8wcaSyMWc4GJUn4bJs22BTNlRt5ElWl6RuBohxZA7nXwWig5CoLZmCpYpb8L"
    "fBxyCpqJQ";

std::string akpJwk(const std::string& alg, const std::string& kid, const std::string& pub) {
  return R"({"kty": "AKP", "alg": ")" + alg + R"(", "kid": ")" + kid + R"(", "pub": ")" + pub +
         R"("})";
}

std::string jwksOf(const std::vector<std::string>& keys) {
  std::string out = R"({"keys": [)";
  for (size_t i = 0; i < keys.size(); ++i) {
    out += (i == 0 ? "" : ",") + keys[i];
  }
  return out + "]}";
}

const std::string AkpJwks = jwksOf({akpJwk("ML-DSA-44", "mldsa44", MlDsa44PublicKey),
                                    akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey),
                                    akpJwk("ML-DSA-87", "mldsa87", MlDsa87PublicKey)});

#ifndef ENVOY_SSL_OPENSSL

class VerifyJwkAKPTest : public testing::Test {
protected:
  void SetUp() override {
    jwks_ = Jwks::createFrom(AkpJwks, Jwks::Type::JWKS);
    ASSERT_EQ(jwks_->getStatus(), Status::Ok);
    ASSERT_EQ(jwks_->keys().size(), 3);
  }

  JwksPtr jwks_;
};

TEST_F(VerifyJwkAKPTest, MlDsa65KidOK) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(jwt.alg_, "ML-DSA-65");
  EXPECT_EQ(jwt.signature_.size(), 3309);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);

  fuzzJwtSignatureBits(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtVerificationFail);
  });
  fuzzJwtSignatureLength(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtMlDsaSignatureWrongLength);
  });
}

TEST_F(VerifyJwkAKPTest, MlDsa44KidOK) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa44), Status::Ok);
  EXPECT_EQ(jwt.signature_.size(), 2420);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);

  fuzzJwtSignatureBits(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtVerificationFail);
  });
}

TEST_F(VerifyJwkAKPTest, MlDsa87KidOK) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa87), Status::Ok);
  EXPECT_EQ(jwt.signature_.size(), 4627);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);

  fuzzJwtSignatureBits(jwt, [this](const Jwt& jwt) {
    EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwtVerificationFail);
  });
}

TEST_F(VerifyJwkAKPTest, NoKidOK) {
  // Without a kid, only the key whose alg matches is tried.
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65NoKid), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);
}

TEST_F(VerifyJwkAKPTest, NonExistKidFail) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65NonExistKid), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, SignedByOtherKeyFail) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65WrongKey), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwtVerificationFail);
}

TEST_F(VerifyJwkAKPTest, TamperedPayloadFail) {
  // Swap the payload for another one, keeping the ML-DSA-65 signature.
  std::vector<std::string> parts = absl::StrSplit(JwtMlDsa65, '.');
  ASSERT_EQ(parts.size(), 3);
  parts[1] = "eyJpc3MiOiJodHRwczovL2V4YW1wbGUuY29tIiwic3ViIjoiYWRtaW5AZXhhbXBsZS5jb20ifQ";
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(absl::StrJoin(parts, ".")), Status::Ok);
  EXPECT_EQ(jwt.sub_, "admin@example.com");
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwtVerificationFail);
}

TEST_F(VerifyJwkAKPTest, KeyOnlyVerifiesItsOwnAlg) {
  // Signed by the ML-DSA-44 key, but the header says ML-DSA-65.
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa44KeyClaims65), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, PubkeyNoKidOK) {
  jwks_ = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-65", "", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);

  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::Ok);
}

TEST_F(VerifyJwkAKPTest, RsaTokenRefusedByAkpKey) {
  // An AKP key with the RSA key's kid does not verify an RS256 token.
  jwks_ = Jwks::createFrom(
      jwksOf({akpJwk("ML-DSA-65", "b3319a147514df7ee5e4bcdee51350cc890cc89e", MlDsa65PublicKey)}),
      Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);

  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtRs256), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_, 1), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, MlDsaTokenRefusedByRsaKey) {
  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65RsaKid), Status::Ok);

  jwks_ = Jwks::createFrom(jwksOf({RsaKeyJwk}), Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);

  // Also when the RSA key has no alg, which would otherwise let it try any alg.
  std::string rsa_no_alg = RsaKeyJwk;
  const std::string alg_claim = R"("alg": "RS256",)";
  rsa_no_alg.erase(rsa_no_alg.find(alg_claim), alg_claim.length());
  jwks_ = Jwks::createFrom(jwksOf({rsa_no_alg}), Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, MlDsaTokenRefusedByOkpKey) {
  // An Ed25519 key without alg does not verify ML-DSA either.
  jwks_ = Jwks::createFrom(
      R"({"keys": [{"kty": "OKP", "crv": "Ed25519", "kid": "mldsa65",
                    "x": "6hH43mEbo-h7iigPm9zLKHH5oEc-bjIXD_t4PLPqHLQ"}]})",
      Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);

  Jwt jwt;
  ASSERT_EQ(jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(verifyJwt(jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST_F(VerifyJwkAKPTest, MixedJwksOK) {
  // RSA beside AKP keys: both RS256 and ML-DSA tokens verify, each with its own key.
  jwks_ = Jwks::createFrom(jwksOf({RsaKeyJwk, akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey),
                                   akpJwk("ML-DSA-44", "mldsa44", MlDsa44PublicKey)}),
                           Jwks::Type::JWKS);
  ASSERT_EQ(jwks_->getStatus(), Status::Ok);
  ASSERT_EQ(jwks_->keys().size(), 3);

  Jwt rsa_jwt;
  ASSERT_EQ(rsa_jwt.parseFromString(JwtRs256), Status::Ok);
  EXPECT_EQ(verifyJwt(rsa_jwt, *jwks_, 1), Status::Ok);

  Jwt mldsa_jwt;
  ASSERT_EQ(mldsa_jwt.parseFromString(JwtMlDsa65), Status::Ok);
  EXPECT_EQ(verifyJwt(mldsa_jwt, *jwks_), Status::Ok);

  Jwt no_kid_jwt;
  ASSERT_EQ(no_kid_jwt.parseFromString(JwtMlDsa65NoKid), Status::Ok);
  EXPECT_EQ(verifyJwt(no_kid_jwt, *jwks_), Status::Ok);

  // An ML-DSA token whose kid names the RSA key finds no key to verify it.
  Jwt rsa_kid_jwt;
  ASSERT_EQ(rsa_kid_jwt.parseFromString(JwtMlDsa65RsaKid), Status::Ok);
  EXPECT_EQ(verifyJwt(rsa_kid_jwt, *jwks_), Status::JwksKidAlgMismatch);
}

TEST(JwksParseAKPTest, GoodAKP) {
  auto jwks = Jwks::createFrom(AkpJwks, Jwks::Type::JWKS);
  ASSERT_EQ(jwks->getStatus(), Status::Ok);
  ASSERT_EQ(jwks->keys().size(), 3);
  EXPECT_EQ(jwks->keys()[0]->kty_, "AKP");
  EXPECT_EQ(jwks->keys()[0]->alg_, "ML-DSA-44");
  EXPECT_NE(jwks->keys()[0]->mldsa44_key_, nullptr);
  EXPECT_EQ(jwks->keys()[1]->alg_, "ML-DSA-65");
  EXPECT_NE(jwks->keys()[1]->mldsa65_key_, nullptr);
  EXPECT_EQ(jwks->keys()[1]->mldsa44_key_, nullptr);
  EXPECT_EQ(jwks->keys()[2]->alg_, "ML-DSA-87");
  EXPECT_NE(jwks->keys()[2]->mldsa87_key_, nullptr);
}

TEST(JwksParseAKPTest, AlgDoesNotMatchKeySize) {
  // An ML-DSA-65 public key published as ML-DSA-44, and the other way round.
  auto jwks =
      Jwks::createFrom(jwksOf({akpJwk("ML-DSA-44", "a", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubWrongLength);
  jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-65", "a", MlDsa44PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubWrongLength);
  jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-87", "a", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubWrongLength);
}

TEST(JwksParseAKPTest, BadAKPKeyIgnoredBesideGoodOne) {
  // A bad AKP key does not stop the other keys from loading.
  auto jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-44", "a", MlDsa65PublicKey), RsaKeyJwk}),
                               Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::Ok);
  ASSERT_EQ(jwks->keys().size(), 1);
  EXPECT_EQ(jwks->keys()[0]->kty_, "RSA");
}

TEST(JwksParseAKPTest, PrivRefused) {
  // A valid public key that also carries "priv" is refused (RFC 9964 section 3), and the other
  // keys in the JWKS still load.
  std::string with_priv = akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey);
  const std::string seed = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
  with_priv.insert(with_priv.size() - 1, R"(, "priv": ")" + seed + R"(")");
  auto jwks = Jwks::createFrom(jwksOf({with_priv}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPKeyHasPriv);

  jwks = Jwks::createFrom(jwksOf({with_priv, RsaKeyJwk}), Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::Ok);
  ASSERT_EQ(jwks->keys().size(), 1);
  EXPECT_EQ(jwks->keys()[0]->kty_, "RSA");
}

TEST(JwksParseAKPTest, PaddedPubRefused) {
  // RFC 7515 section 2: base64url without padding. ML-DSA-44 (1312 bytes) and ML-DSA-65 (1952
  // bytes) public keys would need padding; ML-DSA-87 (2592 bytes) never does.
  auto jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-44", "a", MlDsa44PublicKey + "==")}),
                               Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubBadBase64);
  jwks = Jwks::createFrom(jwksOf({akpJwk("ML-DSA-65", "a", MlDsa65PublicKey + "=")}),
                          Jwks::Type::JWKS);
  EXPECT_EQ(jwks->getStatus(), Status::JwksAKPPubBadBase64);
}

#else // ENVOY_SSL_OPENSSL

// The OpenSSL compatibility layer has no ML-DSA: AKP keys are refused with a clear status, the
// ML-DSA algorithms are not implemented, and the other keys in a JWKS still load.
TEST(VerifyJwkAKPOpenSslTest, NotSupported) {
  auto akp = Jwks::createFrom(AkpJwks, Jwks::Type::JWKS);
  EXPECT_EQ(akp->getStatus(), Status::JwksAKPKeyNotSupported);

  auto mixed = Jwks::createFrom(
      jwksOf({RsaKeyJwk, akpJwk("ML-DSA-65", "mldsa65", MlDsa65PublicKey)}), Jwks::Type::JWKS);
  EXPECT_EQ(mixed->getStatus(), Status::Ok);
  ASSERT_EQ(mixed->keys().size(), 1);

  Jwt rsa_jwt;
  ASSERT_EQ(rsa_jwt.parseFromString(JwtRs256), Status::Ok);
  EXPECT_EQ(verifyJwt(rsa_jwt, *mixed, 1), Status::Ok);

  Jwt mldsa_jwt;
  EXPECT_EQ(mldsa_jwt.parseFromString(JwtMlDsa65), Status::JwtHeaderNotImplementedAlg);
}

#endif // ENVOY_SSL_OPENSSL

// The numeric value of a Status is published in jwt_authn's failed_status_in_metadata, so adding
// a value must not renumber the existing ones.
TEST(StatusNumbersTest, ExistingValuesKeepTheirNumbers) {
  EXPECT_EQ(static_cast<int>(Status::JwtMissed), 1);
  EXPECT_EQ(static_cast<int>(Status::JwtExpired), 3);
  EXPECT_EQ(static_cast<int>(Status::JwtUnknownIssuer), 24);
  EXPECT_EQ(static_cast<int>(Status::JwtAudienceNotAllowed), 25);
  EXPECT_EQ(static_cast<int>(Status::JwksFetchFail), 40);
  EXPECT_EQ(static_cast<int>(Status::JwtAlgorithmNotAllowed), 73);
  EXPECT_EQ(static_cast<int>(Status::JwtMlDsaSignatureWrongLength), 74);
  EXPECT_EQ(static_cast<int>(Status::JwksAKPKeyNotSupported), 82);
  EXPECT_EQ(static_cast<int>(Status::JwksAKPKeyHasPriv), 83);
}

} // namespace
} // namespace JwtVerify
} // namespace Envoy
